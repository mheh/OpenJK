// sv_referee.h -- deterministic "referee" instrumentation layer for the
// engine/game ABI boundary (stepper, recorder, replayer, tracer, checksums).
// All hooks are no-ops unless the referee cvars are engaged.
#pragma once

#include "qcommon/q_shared.h"
#include "qcommon/qcommon.h"

struct client_s;
struct usercmd_s;

// lifecycle
void		SVRef_Init( void );							// register cvars + console commands (SV_Init)
void		SVRef_MapSpawned( const char *mapname );	// end of SV_SpawnServer
void		SVRef_ServerShutdown( void );				// top of SV_Shutdown

// frame stepping
qboolean	SVRef_FrameGate( int *msec );				// top of SV_Frame; qfalse = do not advance sim
void		SVRef_PreGameFrame( void );					// inside sim loop, before GVM_RunFrame
void		SVRef_PostGameFrame( void );				// inside sim loop, after GVM_RunFrame

// seed substitution (GAME_INIT)
int			SVRef_GameSeed( int normalSeed );

// recorder hooks
void		SVRef_OnClientThink( struct client_s *cl, struct usercmd_s *cmd );
void		SVRef_RecordEnterWorld( struct client_s *cl );
void		SVRef_RecordDisconnect( struct client_s *cl );

// boundary tracing
void		SVRef_TraceVmCall( int callnum, intptr_t a0, intptr_t a1, intptr_t a2, intptr_t a3 );
intptr_t	SV_GameSystemCalls( intptr_t *args );		// tracing wrapper (sv_referee.cpp)
intptr_t	SV_GameSystemCalls_Real( intptr_t *args );	// original switch (sv_gameapi.cpp)

// force the legacy vmMain/syscall ABI so all boundary crossings are observable
qboolean	SVRef_ForceLegacy( void );
