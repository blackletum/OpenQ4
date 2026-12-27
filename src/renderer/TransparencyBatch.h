// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __TRANSPARENCY_BATCH_H__
#define __TRANSPARENCY_BATCH_H__

#include <cstdint>

struct viewDef_s;
class idCmdArgs;

// Frame-allocated per-view tile heat overlay (NULL when r_showTransparencyOverdraw != 1).
// Stored on viewDef_t so both OpenGL and Vulkan render threads read immutable frame
// data with zero locks and zero data races.
typedef struct transparencyOverdrawOverlay_s {
	int			tilesX;
	int			tilesY;
	int			maxLayers;
	bool		cappingActive;
	uint8_t *	rawLayers;
	uint8_t *	cappedLayers;
} transparencyOverdrawOverlay_t;

bool R_TransparencyBatch_Active( const struct viewDef_s *viewDef );
void R_TransparencyBatch_ProcessView( struct viewDef_s *viewDef );
void R_TransparencyBatch_Status_f( const idCmdArgs &args );

#endif /* !__TRANSPARENCY_BATCH_H__ */
