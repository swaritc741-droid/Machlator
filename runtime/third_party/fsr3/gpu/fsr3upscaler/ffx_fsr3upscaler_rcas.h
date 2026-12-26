// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
//
// Changed for Machlator (2026-12-24): a thread sharpens four neighbouring pixels, which share their reads.

#define GROUP_SIZE  8
#define FSR_RCAS_DENOISE 1

#include "ffx_core.h"

#if FFX_HALF && defined(__XBOX_SCARLETT) && defined(__XBATG_EXTRA_16_BIT_OPTIMISATION) && (__XBATG_EXTRA_16_BIT_OPTIMISATION == 1)
    #define FSR_RCAS_PREFER_PAIRED_VERSION 1
#else
    #define FSR_RCAS_PREFER_PAIRED_VERSION 0
#endif

void WriteUpscaledOutput(FFX_MIN16_U2 iPxHrPos, FfxFloat32x3 fUpscaledColor)
{
    StoreUpscaledOutput(FFX_MIN16_I2(iPxHrPos), fUpscaledColor);
}

#if FSR_RCAS_PREFER_PAIRED_VERSION
    #define FSR_RCAS_HX2 1
    FfxFloat16x4 FsrRcasLoadHx2(FfxInt16x2 p)
    {
        return FfxFloat16x4(LoadRCAS_Input(p));
    }
    void FsrRcasInputHx2(inout FfxFloat16x2 r, inout FfxFloat16x2 g, inout FfxFloat16x2 b)
    {
        FfxFloat32 e = Exposure();
        r = FfxFloat16x2(r * e);
        g = FfxFloat16x2(g * e);
        b = FfxFloat16x2(b * e);
    }

	#include "fsr1/ffx_fsr1.h"
	
	void CurrFilterPaired(FFX_MIN16_U2 pos)
    {
        FfxFloat16x2 cr;
        FfxFloat16x2 cg;
        FfxFloat16x2 cb;
        FsrRcasHx2(cr, cg, cb, pos, RCASConfig());
		FfxFloat32 InvExposure = 1.0f / Exposure();
		cr = FfxFloat16x2(cr * InvExposure);
        cg = FfxFloat16x2(cg * InvExposure);
        cb = FfxFloat16x2(cb * InvExposure);
		WriteUpscaledOutput(pos, FfxFloat16x3(cr.x, cg.x, cb.x)); //TODO: fix type
        pos.x += 8;
        WriteUpscaledOutput(pos, FfxFloat16x3(cr.y, cg.y, cb.y)); //TODO: fix type
    }	
#else
    #define FSR_RCAS_F 1
    // Machlator: a thread filters four neighbouring pixels (AMD's: four that lie eight apart) and reads the twelve pixels
    // they need between them once, instead of five for each. FsrRcasF asks for the cross around (1, 1).
    FfxFloat32x3 fMlrUp, fMlrLeft, fMlrMiddle, fMlrRight, fMlrDown;
    FfxFloat32x4 FsrRcasLoadF(FfxInt32x2 p)
    {
        return FfxFloat32x4(p.y == 0 ? fMlrUp : p.y == 2 ? fMlrDown : p.x == 0 ? fMlrLeft : p.x == 2 ? fMlrRight : fMlrMiddle, 1.0f);
    }
    FfxFloat32x3 MlrLoadPixel(FfxInt32x2 p)
    {
        return LoadRCAS_Input(p).rgb * Exposure();
    }
    void FsrRcasInputF(inout FfxFloat32 r, inout FfxFloat32 g, inout FfxFloat32 b) {}

    #include "fsr1/ffx_fsr1.h"

    void CurrFilter(FFX_MIN16_U2 pos)
    {
        FfxFloat32x3 c;
        FsrRcasF(c.r, c.g, c.b, FfxUInt32x2(1, 1), RCASConfig());

        c /= Exposure();

        WriteUpscaledOutput(pos, c);
    }

#endif // #if FSR_RCAS_PREFER_PAIRED_VERSION

void RCAS(FfxUInt32x3 LocalThreadId, FfxUInt32x3 WorkGroupId, FfxUInt32x3 Dtid)
{
    // Do remapping of local xy in workgroup for a more PS-like swizzle pattern.
    FfxUInt32x2 gxy = ffxRemapForQuad(LocalThreadId.x) * 2u + FfxUInt32x2(WorkGroupId.x << 4u, WorkGroupId.y << 4u);
#if FSR_RCAS_PREFER_PAIRED_VERSION
    CurrFilterPaired(FFX_MIN16_U2(gxy));
    gxy.y += 8u;
    CurrFilterPaired(FFX_MIN16_U2(gxy));
#else
    const FfxInt32x2 p = FfxInt32x2(gxy);
    const FfxFloat32x3 e00 = MlrLoadPixel(p);
    const FfxFloat32x3 e10 = MlrLoadPixel(p + FfxInt32x2(1, 0));
    const FfxFloat32x3 e01 = MlrLoadPixel(p + FfxInt32x2(0, 1));
    const FfxFloat32x3 e11 = MlrLoadPixel(p + FfxInt32x2(1, 1));

    fMlrUp = MlrLoadPixel(p + FfxInt32x2(0, -1)); fMlrLeft = MlrLoadPixel(p + FfxInt32x2(-1, 0));
    fMlrMiddle = e00; fMlrRight = e10; fMlrDown = e01;
    CurrFilter(FFX_MIN16_U2(gxy));

    fMlrUp = MlrLoadPixel(p + FfxInt32x2(1, -1)); fMlrRight = MlrLoadPixel(p + FfxInt32x2(2, 0));
    fMlrLeft = e00; fMlrMiddle = e10; fMlrDown = e11;
    CurrFilter(FFX_MIN16_U2(gxy + FfxUInt32x2(1, 0)));

    fMlrRight = MlrLoadPixel(p + FfxInt32x2(2, 1)); fMlrDown = MlrLoadPixel(p + FfxInt32x2(1, 2));
    fMlrUp = e10; fMlrLeft = e01; fMlrMiddle = e11;
    CurrFilter(FFX_MIN16_U2(gxy + FfxUInt32x2(1, 1)));

    fMlrLeft = MlrLoadPixel(p + FfxInt32x2(-1, 1)); fMlrDown = MlrLoadPixel(p + FfxInt32x2(0, 2));
    fMlrUp = e00; fMlrMiddle = e01; fMlrRight = e11;
    CurrFilter(FFX_MIN16_U2(gxy + FfxUInt32x2(0, 1)));
#endif
}
