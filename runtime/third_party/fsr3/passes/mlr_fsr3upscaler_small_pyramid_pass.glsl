// Machlator's own pass (MIT): see fsr3upscaler/mlr_fsr3upscaler_small_pyramid.h.
#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

#define FSR3UPSCALER_BIND_SRV_CURRENT_LUMA                          0
#define FSR3UPSCALER_BIND_SRV_PREVIOUS_LUMA                         1
#define FSR3UPSCALER_BIND_SRV_DILATED_MOTION_VECTORS                2
#define FSR3UPSCALER_BIND_SRV_INPUT_EXPOSURE                        3
#define FSR3UPSCALER_BIND_SRV_FARTHEST_DEPTH                        4

#define FSR3UPSCALER_BIND_UAV_FARTHEST_DEPTH_MIP1                   5
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_0                      6
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_1                      7
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_2                      8
// Named by AMD's header, used by nothing here: the compiler leaves them out.
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_3                      9
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_4                      9
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_5                      9
#define FSR3UPSCALER_BIND_UAV_SPD_GLOBAL_ATOMIC                     9
#define FSR3UPSCALER_BIND_CB_SPD                                    10

#define FSR3UPSCALER_BIND_CB_FSR3UPSCALER                           11

#include "fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_shading_change_pyramid.h"
#include "fsr3upscaler/mlr_fsr3upscaler_small_pyramid.h"

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
void main()
{
    MlrSmallPyramid(gl_WorkGroupID.xy, gl_LocalInvocationID.xy);
}
