// Every compute-shader permutation the DLL uses. Compiled offline by tools/compile_shaders.cpp
// (Microsoft d3dcompiler_47, cs_5_0) into src/gen/shaders.bin, which is embedded in the DLL.
// X(enum name, source file, "DEFINE=VALUE;...")
#pragma once

#define VU_SHADER_LIST(X)                                                     \
    /* FSR 1 / bilinear path (shaders/upscale.hlsl), + XFORM within each group */ \
    X(FSR_EASU_X0,     "upscale.hlsl",  "PASS=0;XFORM=0")                     \
    X(FSR_EASU_X1,     "upscale.hlsl",  "PASS=0;XFORM=1")                     \
    X(FSR_EASU_X2,     "upscale.hlsl",  "PASS=0;XFORM=2")                     \
    X(FSR_EASURCAS_X0, "upscale.hlsl",  "PASS=1;XFORM=0")                     \
    X(FSR_EASURCAS_X1, "upscale.hlsl",  "PASS=1;XFORM=1")                     \
    X(FSR_EASURCAS_X2, "upscale.hlsl",  "PASS=1;XFORM=2")                     \
    X(FSR_BILIN_X0,    "upscale.hlsl",  "PASS=2;XFORM=0")                     \
    X(FSR_BILIN_X1,    "upscale.hlsl",  "PASS=2;XFORM=1")                     \
    X(FSR_BILIN_X2,    "upscale.hlsl",  "PASS=2;XFORM=2")                     \
    X(FSR_OUTER_X0,    "upscale.hlsl",  "PASS=3;XFORM=0")                     \
    X(FSR_OUTER_X1,    "upscale.hlsl",  "PASS=3;XFORM=1")                     \
    X(FSR_OUTER_X2,    "upscale.hlsl",  "PASS=3;XFORM=2")                     \
    X(FSR_OUTSH_X0,    "upscale.hlsl",  "PASS=3;XFORM=0;OSHARP=1")            \
    X(FSR_OUTSH_X1,    "upscale.hlsl",  "PASS=3;XFORM=1;OSHARP=1")            \
    X(FSR_OUTSH_X2,    "upscale.hlsl",  "PASS=3;XFORM=2;OSHARP=1")            \
    X(FSR_FXAA_X0,     "upscale.hlsl",  "PASS=4;XFORM=0")                     \
    X(FSR_FXAA_X1,     "upscale.hlsl",  "PASS=4;XFORM=1")                     \
    X(FSR_FXAA_X2,     "upscale.hlsl",  "PASS=4;XFORM=2")                     \
    /* temporal path (shaders/temporal.hlsl) */                               \
    X(T_LUMA_X0,       "temporal.hlsl", "TPASS=0;XFORM=0")                    \
    X(T_LUMA_X1,       "temporal.hlsl", "TPASS=0;XFORM=1")                    \
    X(T_LUMA_X2,       "temporal.hlsl", "TPASS=0;XFORM=2")                    \
    X(T_DOWN_L2,       "temporal.hlsl", "TPASS=2;LEVEL=2")                    \
    X(T_DOWN_L3,       "temporal.hlsl", "TPASS=2;LEVEL=3")                    \
    X(T_DOWN_L4,       "temporal.hlsl", "TPASS=2;LEVEL=4")                    \
    X(T_SEARCH,        "temporal.hlsl", "TPASS=3")                            \
    X(T_LK,            "temporal.hlsl", "TPASS=4")                            \
    X(T_LK_T,          "temporal.hlsl", "TPASS=4;LKTILE=1")                   \
    X(T_ACCUM_X0,      "temporal.hlsl", "TPASS=5;XFORM=0")                    \
    X(T_ACCUM_X1,      "temporal.hlsl", "TPASS=5;XFORM=1")                    \
    X(T_ACCUM_X2,      "temporal.hlsl", "TPASS=5;XFORM=2")                    \
    X(T_ACCUML3_X0,    "temporal.hlsl", "TPASS=5;XFORM=0;SHARPHIST=1")        \
    X(T_ACCUML3_X1,    "temporal.hlsl", "TPASS=5;XFORM=1;SHARPHIST=1")        \
    X(T_ACCUML3_X2,    "temporal.hlsl", "TPASS=5;XFORM=2;SHARPHIST=1")        \
    X(T_OUTCOPY_X0,    "temporal.hlsl", "TPASS=6;XFORM=0;SHARPEN=0")          \
    X(T_OUTCOPY_X1,    "temporal.hlsl", "TPASS=6;XFORM=1;SHARPEN=0")          \
    X(T_OUTCOPY_X2,    "temporal.hlsl", "TPASS=6;XFORM=2;SHARPEN=0")          \
    X(T_OUTRCAS_X0,    "temporal.hlsl", "TPASS=6;XFORM=0;SHARPEN=1")          \
    X(T_OUTRCAS_X1,    "temporal.hlsl", "TPASS=6;XFORM=1;SHARPEN=1")          \
    X(T_OUTRCAS_X2,    "temporal.hlsl", "TPASS=6;XFORM=2;SHARPEN=1")          \
    X(T_COPY,          "temporal.hlsl", "TPASS=7")                            \
    X(T_GLOBAL,        "temporal.hlsl", "TPASS=8")                            \
    X(T_REFINE,        "temporal.hlsl", "TPASS=9;LOCAL=1")                    \
    X(T_REFINE_G,      "temporal.hlsl", "TPASS=9;LOCAL=0")                    \
    X(T_OUTER_X0,      "temporal.hlsl", "TPASS=10;XFORM=0;SHARPEN=0")         \
    X(T_OUTER_X1,      "temporal.hlsl", "TPASS=10;XFORM=1;SHARPEN=0")         \
    X(T_OUTER_X2,      "temporal.hlsl", "TPASS=10;XFORM=2;SHARPEN=0")         \
    X(T_OUTERSH_X0,    "temporal.hlsl", "TPASS=10;XFORM=0;SHARPEN=1")         \
    X(T_OUTERSH_X1,    "temporal.hlsl", "TPASS=10;XFORM=1;SHARPEN=1")         \
    X(T_OUTERSH_X2,    "temporal.hlsl", "TPASS=10;XFORM=2;SHARPEN=1")         \
    /* fingerprint, then its last group decides: temporal (FPD) or spatial (FPS) */ \
    X(T_FPD_X0,        "temporal.hlsl", "TPASS=11;FPMODE=1;XFORM=0")          \
    X(T_FPD_X1,        "temporal.hlsl", "TPASS=11;FPMODE=1;XFORM=1")          \
    X(T_FPD_X2,        "temporal.hlsl", "TPASS=11;FPMODE=1;XFORM=2")          \
    X(T_FPS_X0,        "temporal.hlsl", "TPASS=11;FPMODE=2;XFORM=0")          \
    X(T_FPS_X1,        "temporal.hlsl", "TPASS=11;FPMODE=2;XFORM=1")          \
    X(T_FPS_X2,        "temporal.hlsl", "TPASS=11;FPMODE=2;XFORM=2")          \
    X(T_MARGIN_X0,     "temporal.hlsl", "TPASS=13;XFORM=0")                   \
    X(T_MARGIN_X1,     "temporal.hlsl", "TPASS=13;XFORM=1")                   \
    X(T_MARGIN_X2,     "temporal.hlsl", "TPASS=13;XFORM=2")                   \
    /* [upscale] fxaa: before the upscale (the source) and after it (the proxy) */ \
    X(T_FXPRE_X0,      "temporal.hlsl", "TPASS=14;FXSTAGE=0;XFORM=0")         \
    X(T_FXPRE_X1,      "temporal.hlsl", "TPASS=14;FXSTAGE=0;XFORM=1")         \
    X(T_FXPRE_X2,      "temporal.hlsl", "TPASS=14;FXSTAGE=0;XFORM=2")         \
    X(T_FXPOST_X0,     "temporal.hlsl", "TPASS=14;FXSTAGE=1;XFORM=0")         \
    X(T_FXPOST_X2,     "temporal.hlsl", "TPASS=14;FXSTAGE=1;XFORM=2")         \
    /* [temporal] opticalFlow=fsr3: FSR 3's optical flow (levels 5..7 of the pyramid, then per level) */ \
    X(T_DOWN_L5,       "temporal.hlsl", "TPASS=2;LEVEL=5")                    \
    X(T_DOWN_L6,       "temporal.hlsl", "TPASS=2;LEVEL=6")                    \
    X(T_DOWN_L7,       "temporal.hlsl", "TPASS=2;LEVEL=7")                    \
    X(T_OFSEARCH_L1,   "temporal.hlsl", "TPASS=15;LEVEL=1")                   \
    X(T_OFSEARCH_L2,   "temporal.hlsl", "TPASS=15;LEVEL=2")                   \
    X(T_OFSEARCH_L3,   "temporal.hlsl", "TPASS=15;LEVEL=3")                   \
    X(T_OFSEARCH_L4,   "temporal.hlsl", "TPASS=15;LEVEL=4")                   \
    X(T_OFSEARCH_L5,   "temporal.hlsl", "TPASS=15;LEVEL=5")                   \
    X(T_OFSEARCH_L6,   "temporal.hlsl", "TPASS=15;LEVEL=6")                   \
    X(T_OFSEARCH_L7,   "temporal.hlsl", "TPASS=15;LEVEL=7")                   \
    X(T_OFFILTER_L1,   "temporal.hlsl", "TPASS=16;LEVEL=1")                   \
    X(T_OFFILTER_L2,   "temporal.hlsl", "TPASS=16;LEVEL=2")                   \
    X(T_OFFILTER_L3,   "temporal.hlsl", "TPASS=16;LEVEL=3")                   \
    X(T_OFFILTER_L4,   "temporal.hlsl", "TPASS=16;LEVEL=4")                   \
    X(T_OFFILTER_L5,   "temporal.hlsl", "TPASS=16;LEVEL=5")                   \
    X(T_OFFILTER_L6,   "temporal.hlsl", "TPASS=16;LEVEL=6")                   \
    X(T_OFFILTER_L7,   "temporal.hlsl", "TPASS=16;LEVEL=7")                   \
    X(T_OFSCALE_L2,    "temporal.hlsl", "TPASS=17;LEVEL=2")                   \
    X(T_OFSCALE_L3,    "temporal.hlsl", "TPASS=17;LEVEL=3")                   \
    X(T_OFSCALE_L4,    "temporal.hlsl", "TPASS=17;LEVEL=4")                   \
    X(T_OFSCALE_L5,    "temporal.hlsl", "TPASS=17;LEVEL=5")                   \
    X(T_OFSCALE_L6,    "temporal.hlsl", "TPASS=17;LEVEL=6")                   \
    X(T_OFSCALE_L7,    "temporal.hlsl", "TPASS=17;LEVEL=7")                   \
    X(T_COPY_OF,       "temporal.hlsl", "TPASS=7;OFCOPY=1")                   \
    /* [temporal] depth=alpha: inverse depth in the source's alpha (global fit, refinement, accumulation), with the head model */ \
    X(T_GLOBAL_D,      "temporal.hlsl", "TPASS=8;DEPTH=1;HMODEL=1")           \
    X(T_REFINE_D,      "temporal.hlsl", "TPASS=9;LOCAL=1;DEPTH=1;HMODEL=1")   \
    X(T_REFINE_G_D,    "temporal.hlsl", "TPASS=9;LOCAL=0;DEPTH=1;HMODEL=1")   \
    X(T_ACCUMD_X0,     "temporal.hlsl", "TPASS=5;XFORM=0;DEPTH=1;HMODEL=1")   \
    X(T_ACCUMD_X1,     "temporal.hlsl", "TPASS=5;XFORM=1;DEPTH=1;HMODEL=1")   \
    X(T_ACCUMD_X2,     "temporal.hlsl", "TPASS=5;XFORM=2;DEPTH=1;HMODEL=1")   \
    X(T_ACCUML3D_X0,   "temporal.hlsl", "TPASS=5;XFORM=0;SHARPHIST=1;DEPTH=1;HMODEL=1") \
    X(T_ACCUML3D_X1,   "temporal.hlsl", "TPASS=5;XFORM=1;SHARPHIST=1;DEPTH=1;HMODEL=1") \
    X(T_ACCUML3D_X2,   "temporal.hlsl", "TPASS=5;XFORM=2;SHARPHIST=1;DEPTH=1;HMODEL=1") \
    /* [temporal] headModel=turn / pose: the head model without depth (block search, global fit, refinement) */ \
    X(T_SEARCH_H,      "temporal.hlsl", "TPASS=3;HMODEL=1")                   \
    X(T_GLOBAL_H,      "temporal.hlsl", "TPASS=8;HMODEL=1")                   \
    X(T_REFINE_H,      "temporal.hlsl", "TPASS=9;LOCAL=1;HMODEL=1")           \
    X(T_REFINE_G_H,    "temporal.hlsl", "TPASS=9;LOCAL=0;HMODEL=1")           \
    /* [temporal] frames: the last frames kept (RING) and gathered in place of the history, with depth=alpha and headModel=pose */ \
    X(T_GLOBAL_DF,     "temporal.hlsl", "TPASS=8;DEPTH=1;HMODEL=1;FRAMES=1")  \
    X(T_RING_X0,       "temporal.hlsl", "TPASS=18;XFORM=0")                   \
    X(T_RING_X1,       "temporal.hlsl", "TPASS=18;XFORM=1")                   \
    X(T_RING_X2,       "temporal.hlsl", "TPASS=18;XFORM=2")                   \
    X(T_RINGCHK_X0,    "temporal.hlsl", "TPASS=19;XFORM=0")                   \
    X(T_RINGCHK_X1,    "temporal.hlsl", "TPASS=19;XFORM=1")                   \
    X(T_RINGCHK_X2,    "temporal.hlsl", "TPASS=19;XFORM=2")                   \
    X(T_ACCUMF_X0,     "temporal.hlsl", "TPASS=5;XFORM=0;DEPTH=1;HMODEL=1;FRAMES=1") \
    X(T_ACCUMF_X1,     "temporal.hlsl", "TPASS=5;XFORM=1;DEPTH=1;HMODEL=1;FRAMES=1") \
    X(T_ACCUMF_X2,     "temporal.hlsl", "TPASS=5;XFORM=2;DEPTH=1;HMODEL=1;FRAMES=1") \
    X(T_ACCUML3F_X0,   "temporal.hlsl", "TPASS=5;XFORM=0;SHARPHIST=1;DEPTH=1;HMODEL=1;FRAMES=1") \
    X(T_ACCUML3F_X1,   "temporal.hlsl", "TPASS=5;XFORM=1;SHARPHIST=1;DEPTH=1;HMODEL=1;FRAMES=1") \
    X(T_ACCUML3F_X2,   "temporal.hlsl", "TPASS=5;XFORM=2;SHARPHIST=1;DEPTH=1;HMODEL=1;FRAMES=1") \
    X(T_RINGCELL,      "temporal.hlsl", "TPASS=20")                           \
    X(T_REFINE_DF,     "temporal.hlsl", "TPASS=9;LOCAL=1;DEPTH=1;HMODEL=1;FRAMES=1") \
    X(T_REFINE_G_DF,   "temporal.hlsl", "TPASS=9;LOCAL=0;DEPTH=1;HMODEL=1;FRAMES=1") \
    /* [temporal] depthWarp: at a refresh, the frame moved by the eye's movement since the game rendered it */ \
    X(T_WMAX,          "temporal.hlsl", "TPASS=21")                           \
    X(T_WPLAN,         "temporal.hlsl", "TPASS=23")                           \
    X(T_WARP,          "temporal.hlsl", "TPASS=24")                           \
    X(T_WMASK,         "temporal.hlsl", "TPASS=25;HMODEL=1")                  \
    /* [temporal] poseSource: SteamVR's table of frames read on the GPU, into a run's parameters (POSE) */ \
    X(T_POSE,          "temporal.hlsl", "TPASS=26")

#ifdef __cplusplus
namespace vu {
enum ShaderId : int {
#define VU_ENUM_ENTRY(name, file, defs) SH_##name,
    VU_SHADER_LIST(VU_ENUM_ENTRY)
#undef VU_ENUM_ENTRY
    SH_COUNT
};
}
#endif
