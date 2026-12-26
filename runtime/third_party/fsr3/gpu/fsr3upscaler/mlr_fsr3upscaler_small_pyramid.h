// Machlator's own pass (not part of AMD's SDK; MIT like the rest of the project's code), 2026-12-24: what a frame reads of
// AMD's luma pyramid and shading change pyramid, in one pass.
//
// The two are single pass downsamplers of 256 threads a group that make the full mip chain. ShadingChange reads the first
// three mips of the second and two of its four channels. Of the first a frame without automatic exposure reads only the
// half-size image of the farthest depth. This pass makes those four images and nothing else: no counter, no shared arrays
// of unused channels, and no clear of the chain. Every sum is taken in the order of AMD's downsampler and nothing is
// rounded in between, so the images are the same to the last bit; the luma's five texels come from two gathers.

FFX_GROUPSHARED FfxFloat32x2 mlrMip0[8][8];

// The five texels around iBasePos (iSampleOffsets), each held inside iSize as ClampLoad holds it: two gathers whose corners
// meet in the middle texel. Their order does not matter: the set is sorted.
SampleSet MlrGatherCross(FFX_PARAMETER_IN texture2D tLuma, const FfxInt32x2 iBasePos, const FfxInt32x2 iSize)
{
    const FfxInt32x2   iLast   = iSize - 1;
    const FfxInt32x2   iPos    = clamp(iBasePos, FfxInt32x2(0, 0), iLast);
    const FfxFloat32x2 fTexel  = 1.0f / FfxFloat32x2(MaxRenderSize());  // both luma images have this size
    const FfxFloat32x4 fTL     = textureGather(sampler2D(tLuma, s_PointClamp), FfxFloat32x2(iPos) * fTexel);
    const FfxFloat32x4 fBR     = textureGather(sampler2D(tLuma, s_PointClamp), FfxFloat32x2(iPos + 1) * fTexel);
    const FfxFloat32   fMiddle = fTL.y;

    SampleSet fSet;
    fSet.fSamples[0] = fMiddle;
    fSet.fSamples[1] = iBasePos.x > iLast.x ? fMiddle : fTL.x;
    fSet.fSamples[2] = FfxUInt32(iBasePos.x) >= FfxUInt32(iLast.x) ? fMiddle : fBR.z;  // also where iBasePos.x < 0
    fSet.fSamples[3] = iBasePos.y > iLast.y ? fMiddle : fTL.z;
    fSet.fSamples[4] = FfxUInt32(iBasePos.y) >= FfxUInt32(iLast.y) ? fMiddle : fBR.x;
    return fSet;
}

// ComputeMinimumDifference with the same result: it walks through the two sorted sets by two indices, here the sets are
// moved down instead, so that nothing is indexed and a compiler can work on the four pixels of a thread side by side.
FfxFloat32 MlrMinimumDifference(SampleSet fSet0, SampleSet fSet1)
{
    SortSet(fSet0);
    SortSet(fSet1);

    FfxFloat32 fMinDiff = FSR3UPSCALER_FP16_MAX - 1;
    FfxBoolean bEqual   = false;  // two luma values met that are the same: no change of the shading
    FFX_UNROLL
    for (FfxInt32 i = 0; i < SHADING_CHANGE_SET_SIZE; i++) {
        const FfxFloat32 f0 = fSet0.fSamples[0];
        const FfxFloat32 f1 = fSet1.fSamples[0];
        const FfxFloat32 fChange = 1.0f - ffxMin(f0, f1) / ffxMax(f0, f1);  // both are FSR3UPSCALER_EPSILON or more
        bEqual   = bEqual || !(abs(f0 - f1) > FSR3UPSCALER_FP16_MIN);
        fMinDiff = abs(fChange) < abs(fMinDiff) ? (f0 > f1 ? fChange : -fChange) : fMinDiff;

        const FfxBoolean bNext0 = f0 < f1;
        FFX_UNROLL
        for (FfxInt32 j = 0; j < SHADING_CHANGE_SET_SIZE - 1 - i; j++) fSet0.fSamples[j] = bNext0 ? fSet0.fSamples[j + 1] : fSet0.fSamples[j];
        const FfxBoolean bNext1 = fSet0.fSamples[0] >= f1;  // AMD's walk looks at the new value of the first set
        FFX_UNROLL
        for (FfxInt32 j = 0; j < SHADING_CHANGE_SET_SIZE - 1 - i; j++) fSet1.fSamples[j] = bNext1 ? fSet1.fSamples[j + 1] : fSet1.fSamples[j];
    }
    return bEqual || !(fMinDiff < FSR3UPSCALER_FP16_MAX - 1) ? 0.0f : fMinDiff;
}

// SpdLoadSourceImage without its two constant channels.
FfxFloat32x2 MlrLoadSource(const FfxInt32x2 iPxPos)
{
    const FfxInt32x2   iPxSamplePos   = ClampLoad(iPxPos, FfxInt32x2(0, 0), FfxInt32x2(RenderSize()));
    const FfxFloat32x2 fMotionVector  = LoadDilatedMotionVector(iPxSamplePos);
    const FfxFloat32x2 fUv            = (iPxSamplePos + 0.5f) / RenderSize();
    const FfxFloat32x2 fUvJittered    = fUv + Jitter() / RenderSize();
    const FfxFloat32x2 fReprojectedUv = fUv + PreviousFrameJitter() / PreviousFrameRenderSize() + fMotionVector;

    SampleSet fCurrent  = MlrGatherCross(r_current_luma, FfxInt32x2(floor(fUvJittered * RenderSize())), RenderSize());
    SampleSet fPrevious = MlrGatherCross(r_previous_luma, FfxInt32x2(floor(fReprojectedUv * PreviousFrameRenderSize())), PreviousFrameRenderSize());
    FFX_UNROLL
    for (FfxInt32 i = 0; i < SHADING_CHANGE_SET_SIZE; i++) {
        fCurrent.fSamples[i]  = ffxMax(fCurrent.fSamples[i] * Exposure(), FSR3UPSCALER_EPSILON);
        fPrevious.fSamples[i] = ffxMax(fPrevious.fSamples[i] * DeltaPreExposure() * Exposure(), FSR3UPSCALER_EPSILON);
    }
    const FfxFloat32 fDiff = IsUvInside(fReprojectedUv) ? MlrMinimumDifference(fCurrent, fPrevious) : 0.0f;
    return FfxFloat32x2(fDiff, (fDiff != 0.0f) ? sign(fDiff) : 0.0f);
}
FfxFloat32 MlrFarthestDepthMip1(const FfxInt32x2 iPxPos)
{
    const FfxInt32x2 iLast  = RenderSize() - 1;
    const FfxInt32x2 iPos   = ffxMin(iPxPos, iLast);
    FfxFloat32x4     fDepth = textureGather(sampler2D(r_farthest_depth, s_PointClamp), FfxFloat32x2(iPos + 1) / FfxFloat32x2(MaxRenderSize()));
    // x = (0, 1), y = (1, 1), z = (1, 0), w = (0, 0); a texel past the frame is its last one
    if (iPos.x == iLast.x) fDepth = fDepth.xxww;
    if (iPos.y == iLast.y) fDepth = fDepth.wzzw;
    return (fDepth.w + fDepth.x + fDepth.z + fDepth.y) * 0.25f;
}

FfxFloat32x2 MlrReduce(const FfxUInt32x2 p)
{
    return (mlrMip0[p.y][p.x] + mlrMip0[p.y][p.x + 1] + mlrMip0[p.y + 1][p.x] + mlrMip0[p.y + 1][p.x + 1]) * 0.25f;
}

void MlrStoreMip(const FfxInt32x2 iPxPos, const FfxFloat32x2 fValue, const FfxUInt32 uMip)
{
    StorePyramid(iPxPos, fValue, uMip);
}

void MlrSmallPyramid(const FfxUInt32x2 uGroup, const FfxUInt32x2 uThread)
{
    const FfxInt32x2 iPxPos  = FfxInt32x2(uGroup * 8 + uThread);
    const FfxInt32x2 iSource = iPxPos * 2;
    StoreFarthestDepthMip1(iPxPos, MlrFarthestDepthMip1(iSource));

    const FfxFloat32x2 v0 = MlrLoadSource(iSource);
    const FfxFloat32x2 v1 = MlrLoadSource(iSource + FfxInt32x2(0, 1));
    const FfxFloat32x2 v2 = MlrLoadSource(iSource + FfxInt32x2(1, 0));
    const FfxFloat32x2 v3 = MlrLoadSource(iSource + FfxInt32x2(1, 1));
    const FfxFloat32x2 fMip0 = (v0 + v1 + v2 + v3) * 0.25f;
    MlrStoreMip(iPxPos, fMip0, 0);
    mlrMip0[uThread.y][uThread.x] = fMip0;
    memoryBarrierShared();
    barrier();

    if (all(lessThan(uThread, FfxUInt32x2(2, 2)))) {
        const FfxUInt32x2  p     = uThread * 4;
        const FfxInt32x2   iMip1 = FfxInt32x2(uGroup * 4 + uThread * 2);
        const FfxFloat32x2 a = MlrReduce(p);
        const FfxFloat32x2 b = MlrReduce(p + FfxUInt32x2(2, 0));
        const FfxFloat32x2 c = MlrReduce(p + FfxUInt32x2(0, 2));
        const FfxFloat32x2 d = MlrReduce(p + FfxUInt32x2(2, 2));
        MlrStoreMip(iMip1, a, 1);
        MlrStoreMip(iMip1 + FfxInt32x2(1, 0), b, 1);
        MlrStoreMip(iMip1 + FfxInt32x2(0, 1), c, 1);
        MlrStoreMip(iMip1 + FfxInt32x2(1, 1), d, 1);
        MlrStoreMip(FfxInt32x2(uGroup * 2 + uThread), (a + b + c + d) * 0.25f, 2);
    }
}
