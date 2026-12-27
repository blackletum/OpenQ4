// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __GL_GPU_DRIVEN_H__
#define __GL_GPU_DRIVEN_H__

/*
===============================================================================

	OpenGL 4.3+ GPU-Driven Visibility + Conservative Hi-Z Occlusion Culling &
	Multi-Draw Indirect (REN-16).

	- Lazily initializes GL 4.3 compute culling, conservative power-of-two MAX
	  Hi-Z pyramid, and resident position-only static mega-VBO/mega-IBO ONLY
	  when r_occlusionCulling > 0 && r_occlusionGpuDriven 1.
	- When disabled, performs zero GL calls and zero allocations (exact 0.0000
	  rollback).
	- Executes two-phase Hi-Z occlusion culling (Phase 1 prevHiZ + Phase 2
	  currHiZ disocclusion rescue, zero popping) on 1x single-sampled main views,
	  and frustum-only GPU-driven MDI under MSAA (avoiding non-conservative
	  sample-0 depth resolves and GL_INVALID_OPERATION on MSAA FBO copies).
	- Uses GL_ARB_multi_draw_indirect (core GL 4.3 glMultiDrawElementsIndirect,
	  plus glMultiDrawElementsIndirectCount when GL 4.6 is available).

===============================================================================
*/

struct drawSurf_s;

typedef bool ( *glGpuDrivenSurfFilter_t )( const struct drawSurf_s *surf );

bool	GL_GpuDriven_Active( void );
void	GL_GpuDriven_Shutdown( void );
void	GL_GpuDriven_InvalidateHistory( void );

// Prepare Phase 1 GPU-driven MDI depth prepass for eligible solid opaque
// surfaces matching optional `filter`. Returns true if GPU-driven MDI owns
// the eligible opaque surfaces (and writes non-MDI surfaces into outFallbackSurfs
// for the caller to draw before calling GL_GpuDriven_FinishDepthPhase).
bool	GL_GpuDriven_BeginDepthPhase(
			struct drawSurf_s **drawSurfs,
			int numDrawSurfs,
			glGpuDrivenSurfFilter_t filter,
			bool allowHiZ,
			idList<struct drawSurf_s *> &outFallbackSurfs,
			int &outHandledSurfaces );

// Emit Phase 1 MDI depth draws.
void	GL_GpuDriven_DrawDepthPhase1( void );

// Copy current single-sampled depth into conservative Hi-Z pyramid, execute
// Phase 2 disocclusion rescue MDI draws (if two-phase ran), and restore all
// legacy GL / R_GLStateCache / vertexCache state cleanly.
void	GL_GpuDriven_FinishDepthPhase( void );

#endif /* !__GL_GPU_DRIVEN_H__ */
