// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef OPENQ4_HITCH_LOG_LOCAL_H
#define OPENQ4_HITCH_LOG_LOCAL_H

#include "FrameWorkProfile.h"

class idCmdArgs;

// idCommonLocal::Frame drives these on the clock that profileFrameWork uses.
void	HitchLog_BeginFrame( double nowMsec );
void	HitchLog_Mark( openq4::FrameWorkPhase phase, double nowMsec );
void	HitchLog_AbortFrame( void );
void	HitchLog_EndFrame( int frame, double nowMsec, bool loading, int gameMsec, int frontEndMsec, int backEndMsec );
void	HitchLog_List_f( const idCmdArgs &args );

// Around whatever makes the main thread wait for work it shares with the worker
// threads; its own part of that work counts as well.
class hitchJobScope_t {
public:
	hitchJobScope_t();
	~hitchJobScope_t();
	hitchJobScope_t( const hitchJobScope_t & ) = delete;
	hitchJobScope_t &operator=( const hitchJobScope_t & ) = delete;
private:
	const bool		counted;
	const double	begin;
};

#endif
