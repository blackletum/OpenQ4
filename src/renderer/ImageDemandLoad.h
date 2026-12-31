// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef __IMAGEDEMANDLOAD_H__
#define __IMAGEDEMANDLOAD_H__

/*
===============================================================================

	Loading a texture that a draw finds missing.

	The Vulkan back end looks images up by handle, so a missing one has to be
	asked for. Asking used to load it inside the draw, a hitch for every file,
	and could not load at all while the next front end overlaps the back end
	(r_vkRenderThread 2), because files are read on the main thread only.

	A draw now asks R_ImageDemand_Resolve. The image is queued once however
	often it is asked for, the draw uses a stand-in, and the main thread loads
	what is queued between two frames, within a time and byte budget. Source
	images are decoded by the image workers in the meantime.

	Some draws cannot use a stand-in: menus, fonts, loading screens, captures
	and demo playback. Those still load at once wherever files may be read.

===============================================================================
*/

class idImage;
struct viewDef_s;

// How much a request matters, least first. A repeated request raises the class
// of an image that is already queued and never lowers it.
enum imageDemandClass_t : unsigned char {
	IMAGE_DEMAND_NONE = 0,
	IMAGE_DEMAND_OFFSCREEN,		// ray tracing: nothing the player looks at directly
	IMAGE_DEMAND_DRAWN			// a draw of this frame wanted it
};

// Whether a load of this image can be tried now. A failed load is not repeated
// for a few seconds, because every attempt reads and decodes the file, and a
// device that waits for a restart loads everything when it restarts.
bool	R_ImageDemand_MayLoad( const idImage *image );

// Loads the image on the calling thread unless that cannot be tried now.
// Returns true when it is resident afterwards.
bool	R_ImageDemand_LoadNow( idImage *image );

// Queues the image for the main thread. Callable from any thread; allocates nothing.
void	R_ImageDemand_Request( idImage *image, imageDemandClass_t demandClass );

// What a draw or its preparation does with a missing image: loads it now where
// a stand-in will not do and files may be read, otherwise queues it. Returns
// true when the image is resident.
bool	R_ImageDemand_Resolve( idImage *image, const viewDef_s *view );

// The image is queued or being decoded, so a stand-in for it is a short one.
bool	R_ImageDemand_IsPending( const idImage *image );

// Main thread, between frames: loads what is queued within the frame's budget.
void	R_ImageDemand_Service( void );

// A load the front end asks for by name, usually while a declaration is
// parsed. Counted, because one during play stalls its frame like one in a draw.
void	R_ImageDemand_FrontEndLoad( idImage *image );

// Logs the loads that stalled play since the last level load, if there were any.
void	R_ImageDemand_ReportPlay( void );

// Forgets every request, every running decode and every failed attempt. The
// caller purges, reloads or destroys the images.
void	R_ImageDemand_Clear( void );

// requests not finished yet, decodes included
int		R_ImageDemand_Pending( void );

// decodes handed to the image workers and not taken back yet
int		R_ImageDemand_DecodesInFlight( void );

void	R_ImageDemand_Init( void );

#endif /* !__IMAGEDEMANDLOAD_H__ */
