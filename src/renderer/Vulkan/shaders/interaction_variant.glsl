#ifndef OPENQ4_INTERACTION_VARIANT_GLSL
#define OPENQ4_INTERACTION_VARIANT_GLSL
// What a pipeline of the direct-light shaders leaves out (r_vkInteractionVariants).
//
// One interaction shader serves classic and native PBR surfaces, every optional
// effect and every shadow filter, chosen by uniforms. A driver compiles all of
// it into each pipeline, two copies of the shadow filter included. These
// constants let a pipeline name what its draws use, so that the rest folds
// away. The defaults leave every choice to the uniforms.
//
// A cleared bit is a promise about the draws, never a setting: the effect must
// be off in their uniforms already, and the picture is the same with and
// without the variant. VulkanInteractionVariant.h holds the C++ side.
//
// A shader without VK_INTERACTION_VARIANTS keeps the plain uniform tests.
#define INTER_CONTACT       1
#define INTER_SKIN          2
#define INTER_DECAL         4
#define INTER_CEL           8
#define INTER_PARALLAX      16
#define INTER_ENHANCED      32
#define INTER_AMBIENT       64
#define INTER_FLAT_DIFFUSE  128
#define INTER_LIGHT_PROFILE 256
#define INTER_COVERAGE      512
#define INTER_SHADOW_DEBUG  1024
#define INTER_MOMENTS       2048
#define INTER_UNION         4096
#define INTER_CASCADES      8192

#ifdef VK_INTERACTION_VARIANTS
// constant 0 is kBentNormals (pbr_environment.glsl)
layout(constant_id = 1) const int kInterMode = 0;		// 0 either, 1 classic, 2 native PBR
layout(constant_id = 2) const int kInterFeatures = -1;	// INTER_ bits a draw may use
layout(constant_id = 3) const int kShadowFilter = 0;	// the light's filter, 0 = from its block
#define INTER_HAS(feature, test) ((kInterFeatures & (feature)) != 0 && (test))
// pc.d.x: 0 a classic draw, 1 native PBR, above that a diagnostic or the
// environment, which no variant draws
#define INTER_NATIVE_PBR (kInterMode == 0 ? pc.d.x > 0.5 : kInterMode == 2)
#define INTER_MODE_ABOVE(mode) (kInterMode == 0 && pc.d.x > (mode))
#else
#define INTER_HAS(feature, test) (test)
#define INTER_NATIVE_PBR (pc.d.x > 0.5)
#define INTER_MODE_ABOVE(mode) (pc.d.x > (mode))
#endif
#endif
