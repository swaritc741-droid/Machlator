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
// Changed for Machlator (2026-12-24): the pass writes only what a later one reads. The counters are written by one thread
// (AMD: the first of them by every thread), the optical flow's vector field is cleared over its own size (one entry per
// block of the flow; AMD: over the render size), and the disocclusion mask not at all: its own pass writes every texel of
// it, and on a frame without that pass (after a reset) nothing reads it.

#ifndef FFX_FRAMEINTERPOLATION_SETUP_H
#define FFX_FRAMEINTERPOLATION_SETUP_H

void setupFrameinterpolationResources(FfxInt32x2 iPxPos)
{
    // Update reset counters
    if (all(FFX_EQUAL(iPxPos, FfxInt32x2(0, 0))))
    {
        StoreCounter(COUNTER_SPD, 0);
        if(Reset() || HasSceneChanged()) {
            StoreCounter(COUNTER_FRAME_INDEX_SINCE_LAST_RESET, 0);
        } else {
            FfxUInt32 counter = RWLoadCounter(COUNTER_FRAME_INDEX_SINCE_LAST_RESET);
            StoreCounter(COUNTER_FRAME_INDEX_SINCE_LAST_RESET, counter + 1);
        }
    }

    // Reset resources
    StoreGameMotionVectorFieldX(iPxPos, 0);
    StoreGameMotionVectorFieldY(iPxPos, 0);

    if (all(FFX_LESS_THAN(iPxPos, GetOpticalFlowSize2())))
    {
        StoreOpticalflowMotionVectorFieldX(iPxPos, 0);
        StoreOpticalflowMotionVectorFieldY(iPxPos, 0);
    }
}

#endif // FFX_FRAMEINTERPOLATION_SETUP_H
