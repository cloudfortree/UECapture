
cbuffer Constants : register(b0) {
    uint  SrcW;
    uint  SrcH;
    uint  DstW;
    uint  DstH;
    uint  ColorKind;     // 0 = SdrSrgb, 1 = HdrScRgbLinear, 2 = Hdr10PqBt2020
    float PaperWhiteNits;// e.g. 200.0
    uint  ModeFlags;     // bit0 = BoxDownsample2x, bit1 = IsP010 (for SEMIPLANAR_PASS), bit2 = PassthroughHdr10Pq
    uint  Pad0;
};

Texture2D<float4> SrcTex : register(t0);
#if defined(TELEMETRY_PASS)
RWByteAddressBuffer OutLuma64 : register(u0);
#elif defined(SEMIPLANAR_PASS)
RWByteAddressBuffer OutYuvBuf : register(u0);
#else
RWTexture2D<unorm float4> DstTex : register(u0);
#endif

float3 LinearToSrgb(float3 m) {
    m = saturate(m);
    float3 lo = m * 12.92;
    float3 hi = 1.055 * pow(max(m, 0.00001), 1.0 / 2.4) - 0.055;
    return (m <= 0.0031308) ? lo : hi;
}

float3 SrgbToLinear(float3 s) {
    s = saturate(s);
    float3 lo = s / 12.92;
    float3 hi = pow(max((s + 0.055) / 1.055, 0.00001), 2.4);
    return (s <= 0.04045) ? lo : hi;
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
    float3 p = pow(max(pq, 1e-6), 1.0 / m2);
    float3 num = max(p - c1, 0.0);
    float3 den = max(c2 - c3 * p, 1e-6);
    return 10000.0 * pow(num / den, 1.0 / m1);
}

float3 LinearNitsToPq(float3 nits) {
    float3 L = saturate(nits / 10000.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 lm = pow(max(L, 1e-12), m1);
    return saturate(pow((c1 + c2 * lm) / (1.0 + c3 * lm), m2));
}

float3 AcesFilmic(float3 x) {
    x = max(x, 0.0);
    float3 num = x * (2.51 * x + 0.03);
    float3 den = x * (2.43 * x + 0.59) + 0.14;
    return saturate(num / den);
}

float3 FetchLinearBt709(int2 pos) {
    pos.x = clamp(pos.x, 0, max(0, int(SrcW) - 1));
    pos.y = clamp(pos.y, 0, max(0, int(SrcH) - 1));
    float3 c = SrcTex.Load(int3(pos, 0)).rgb;
    float white = max(20.0, PaperWhiteNits);
    if (ColorKind == 1u) {
        // scRGB linear: 1.0 == 80 nits, BT.709 primaries
        return AcesFilmic(max(c, 0.0) * (80.0 / white));
    }
    if (ColorKind == 2u) {
        // HDR10 ST.2084 PQ + BT.2020 -> linear nits -> BT.709 -> ACES Filmic
        float3 nits = PqToLinearNits(c) / white;
        float3 bt709 = float3(
             1.660491 * nits.r - 0.587641 * nits.g - 0.072850 * nits.b,
            -0.124550 * nits.r + 1.132900 * nits.g - 0.008349 * nits.b,
            -0.018151 * nits.r - 0.100579 * nits.g + 1.118730 * nits.b);
        return AcesFilmic(max(bt709, 0.0));
    }
    return SrgbToLinear(c);
}

float3 FetchHdr10NitsBt2020(int2 pos) {
    pos.x = clamp(pos.x, 0, max(0, int(SrcW) - 1));
    pos.y = clamp(pos.y, 0, max(0, int(SrcH) - 1));
    float3 c = SrcTex.Load(int3(pos, 0)).rgb;
    float white = max(20.0, PaperWhiteNits);
    if (ColorKind == 2u) {
        return PqToLinearNits(c);
    }
    float3 lin709 = (ColorKind == 1u) ? (max(c, 0.0) * 80.0) : (SrgbToLinear(c) * white);
    return max(0.0, float3(
        0.627404 * lin709.r + 0.329283 * lin709.g + 0.043313 * lin709.b,
        0.069097 * lin709.r + 0.919540 * lin709.g + 0.011362 * lin709.b,
        0.016391 * lin709.r + 0.088013 * lin709.g + 0.895595 * lin709.b));
}

float3 SampleOutputSrgb(uint dx, uint dy, uint outW, uint outH) {
    float3 res = float3(0.0, 0.0, 0.0);
    if ((ModeFlags & 4u) != 0u) {
        // Linear-nits HDR10 BT.2020 + ST.2084 PQ passthrough / bilinear resample (`Correctness #3`)!
        if (outW == SrcW && outH == SrcH && ColorKind == 2u) {
            res = saturate(SrcTex.Load(int3(int(dx), int(dy), 0)).rgb);
        } else {
            float fx = ((float(dx) + 0.5) * float(SrcW)) / float(max(1u, outW)) - 0.5;
            float fy = ((float(dy) + 0.5) * float(SrcH)) / float(max(1u, outH)) - 0.5;
            int x0 = int(floor(fx));
            int y0 = int(floor(fy));
            float wx = fx - float(x0);
            float wy = fy - float(y0);
            float3 n00 = FetchHdr10NitsBt2020(int2(x0,     y0));
            float3 n10 = FetchHdr10NitsBt2020(int2(x0 + 1, y0));
            float3 n01 = FetchHdr10NitsBt2020(int2(x0,     y0 + 1));
            float3 n11 = FetchHdr10NitsBt2020(int2(x0 + 1, y0 + 1));
            res = LinearNitsToPq(lerp(lerp(n00, n10, wx), lerp(n01, n11, wx), wy));
        }
    } else if ((ModeFlags & 1u) != 0u) {
        // Linear-light 2x2 supersampled downsample (preserves specular highlights without dark halos!)
        int2 b = int2(dx * 2u, dy * 2u);
        float3 lin = 0.25 * (
            FetchLinearBt709(b + int2(0, 0)) +
            FetchLinearBt709(b + int2(1, 0)) +
            FetchLinearBt709(b + int2(0, 1)) +
            FetchLinearBt709(b + int2(1, 1)));
        res = ColorKind == 0u ? LinearToSrgb(lin) : LinearToBt709(lin);
    } else if (outW == SrcW && outH == SrcH) {
        if (ColorKind == 0u) {
            res = saturate(SrcTex.Load(int3(int(dx), int(dy), 0)).rgb);
        } else {
            res = LinearToBt709(FetchLinearBt709(int2(int(dx), int(dy))));
        }
    } else {
        // Pure 32-bit float bilinear resample in linear light across full target canvas (zero stale borders on ResizeBuffers!)
        float fx = ((float(dx) + 0.5) * float(SrcW)) / float(max(1u, outW)) - 0.5;
        float fy = ((float(dy) + 0.5) * float(SrcH)) / float(max(1u, outH)) - 0.5;
        int x0 = int(floor(fx));
        int y0 = int(floor(fy));
        float wx = fx - float(x0);
        float wy = fy - float(y0);
        float3 c00 = FetchLinearBt709(int2(x0,     y0));
        float3 c10 = FetchLinearBt709(int2(x0 + 1, y0));
        float3 c01 = FetchLinearBt709(int2(x0,     y0 + 1));
        float3 c11 = FetchLinearBt709(int2(x0 + 1, y0 + 1));
        float3 lin = lerp(lerp(c00, c10, wx), lerp(c01, c11, wx), wy);
        res = ColorKind == 0u ? LinearToSrgb(lin) : LinearToBt709(lin);
    }
    return res;
}

#if defined(TELEMETRY_PASS)
[numthreads(8, 8, 1)]
void CS_Telemetry64(uint3 gtid : SV_GroupThreadID) {
    // 4-tap block average per 8x8 cell so localized motion never slips between point samples!
    uint x0 = (gtid.x * SrcW) / 8u;
    uint x1 = ((gtid.x + 1u) * SrcW) / 8u;
    uint y0 = (gtid.y * SrcH) / 8u;
    uint y1 = ((gtid.y + 1u) * SrcH) / 8u;
    uint pxA = min(SrcW - 1u, x0 + (x1 - x0) / 4u);
    uint pxB = min(SrcW - 1u, x0 + ((x1 - x0) * 3u) / 4u);
    uint pyA = min(SrcH - 1u, y0 + (y1 - y0) / 4u);
    uint pyB = min(SrcH - 1u, y0 + ((y1 - y0) * 3u) / 4u);

    float3 s0 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxA, pyA, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxA, pyA)));
    float3 s1 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxB, pyA, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxB, pyA)));
    float3 s2 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxA, pyB, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxA, pyB)));
    float3 s3 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxB, pyB, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxB, pyB)));
    float3 avgRgb = 0.25 * (s0 + s1 + s2 + s3);
    uint luma = uint(saturate(dot(avgRgb, float3(0.2126, 0.7152, 0.0722))) * 255.0 + 0.5);
    uint idx = gtid.y * 8u + gtid.x;
    OutLuma64.Store(idx * 4u, luma);
}
#elif defined(SEMIPLANAR_PASS)
// Each thread processes a 4x2 pixel macro-strip (aligned to 4-byte DWORD stores in RWByteAddressBuffer!)
// NV12:   Y plane = DstW * DstH bytes;  UV plane = DstW * (DstH / 2) bytes (interleaved U, V)
// P010LE: Y plane = DstW * DstH * 2 bytes (MSB-aligned 10-bit << 6); UV plane = DstW * (DstH / 2) * 2 bytes
uint RgbToY(float3 rgb, float scale, float offset) {
    float3 wY = ((ModeFlags & 4u) != 0u) ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722);
    float y = dot(rgb, wY) * scale + offset;
    return uint(clamp(y + 0.5, 0.0, (scale > 300.0) ? 1023.0 : 255.0));
}
uint2 RgbToUv(float3 rgb, float scale, float mid) {
    float cb = 0.0;
    float cr = 0.0;
    if ((ModeFlags & 4u) != 0u) {
        float y = dot(rgb, float3(0.2627, 0.6780, 0.0593));
        cb = ((rgb.b - y) / 1.8814) * scale + mid;
        cr = ((rgb.r - y) / 1.4746) * scale + mid;
    } else {
        cb = dot(rgb, float3(-0.114572, -0.385428,  0.500000)) * scale + mid;
        cr = dot(rgb, float3( 0.500000, -0.454153, -0.045847)) * scale + mid;
    }
    float mx = (scale > 300.0) ? 1023.0 : 255.0;
    return uint2(uint(clamp(cb + 0.5, 0.0, mx)), uint(clamp(cr + 0.5, 0.0, mx)));
}

[numthreads(8, 8, 1)]
void CS_ConvertSemiPlanar(uint3 dtid : SV_DispatchThreadID) {
    uint isP010 = (ModeFlags & 2u);
    if (isP010 == 0u) {
        // NV12: 1 thread = 4x2 pixels -> two 32-bit Y stores + one 32-bit UV store (U0,V0,U1,V1)
        uint bx = dtid.x * 4u;
        uint by = dtid.y * 2u;
        if (bx >= DstW || by >= DstH) return;

        float3 r00 = SampleOutputSrgb(min(bx + 0u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r01 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r02 = SampleOutputSrgb(min(bx + 2u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r03 = SampleOutputSrgb(min(bx + 3u, DstW - 1u), by + 0u, DstW, DstH);

        float3 r10 = SampleOutputSrgb(min(bx + 0u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r11 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r12 = SampleOutputSrgb(min(bx + 2u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r13 = SampleOutputSrgb(min(bx + 3u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);

        uint yRow0 = RgbToY(r00, 219.0, 16.0) |
                    (RgbToY(r01, 219.0, 16.0) << 8u) |
                    (RgbToY(r02, 219.0, 16.0) << 16u) |
                    (RgbToY(r03, 219.0, 16.0) << 24u);
        uint yRow1 = RgbToY(r10, 219.0, 16.0) |
                    (RgbToY(r11, 219.0, 16.0) << 8u) |
                    (RgbToY(r12, 219.0, 16.0) << 16u) |
                    (RgbToY(r13, 219.0, 16.0) << 24u);

        OutYuvBuf.Store(by * DstW + bx, yRow0);
        OutYuvBuf.Store((by + 1u) * DstW + bx, yRow1);

        uint2 uv0 = RgbToUv(0.25 * (r00 + r01 + r10 + r11), 224.0, 128.0);
        uint2 uv1 = RgbToUv(0.25 * (r02 + r03 + r12 + r13), 224.0, 128.0);
        uint uvWord = uv0.x | (uv0.y << 8u) | (uv1.x << 16u) | (uv1.y << 24u);
        uint uvBase = DstW * DstH;
        OutYuvBuf.Store(uvBase + dtid.y * DstW + bx, uvWord);
    } else {
        // P010LE: 1 thread = 2x2 pixels -> two 32-bit Y stores (2 x uint16 MSB-aligned) + one 32-bit UV store (U16, V16)
        uint bx = dtid.x * 2u;
        uint by = dtid.y * 2u;
        if (bx >= DstW || by >= DstH) return;

        float3 r00 = SampleOutputSrgb(bx + 0u, by + 0u, DstW, DstH);
        float3 r01 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r10 = SampleOutputSrgb(bx + 0u, min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r11 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);

        uint y00 = RgbToY(r00, 876.0, 64.0) << 6u;
        uint y01 = RgbToY(r01, 876.0, 64.0) << 6u;
        uint y10 = RgbToY(r10, 876.0, 64.0) << 6u;
        uint y11 = RgbToY(r11, 876.0, 64.0) << 6u;

        OutYuvBuf.Store((by * DstW + bx) * 2u, y00 | (y01 << 16u));
        OutYuvBuf.Store(((by + 1u) * DstW + bx) * 2u, y10 | (y11 << 16u));

        uint2 uv = RgbToUv(0.25 * (r00 + r01 + r10 + r11), 896.0, 512.0);
        uint uvWord = (uv.x << 6u) | ((uv.y << 6u) << 16u);
        uint uvBase = DstW * DstH * 2u;
        OutYuvBuf.Store(uvBase + (dtid.y * DstW + bx) * 2u, uvWord);
    }
}
#else
[numthreads(16, 16, 1)]
void CS_Convert(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= DstW || dtid.y >= DstH) return;
    float3 rgb = SampleOutputSrgb(dtid.x, dtid.y, DstW, DstH);
    DstTex[dtid.xy] = float4(rgb, 1.0);
}
#endif
