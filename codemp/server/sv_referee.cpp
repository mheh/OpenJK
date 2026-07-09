// sv_referee.cpp -- deterministic "referee" instrumentation layer.
//
// Provides:
//   sv_stepper       (0/1)    gate SV_Frame; frames only advance when granted via ref_step
//   sv_recordInputs  (string) record all client inputs/lifecycle to a file at map load
//   sv_replayInputs  (string) replay a recorded input file through fake clients
//   sv_refSeed       (int)    substitute randomSeed passed to GAME_INIT
//   sv_refTrace      (0/1)    per-frame ring buffer of all engine<->game boundary crossings
//
// Console commands: ref_step [n], ref_dump, ref_trace  (all output prefixed "REF ")
//
// When any referee feature is active the game module is bound through the
// legacy vmMain/syscall ABI (see SVRef_ForceLegacy) so that every boundary
// crossing funnels through VM_Call / SV_GameSystemCalls.

#include <stdlib.h>

#include "server.h"
#include "sv_gameapi.h"
#include "sv_referee.h"

static cvar_t *sv_stepper = NULL;
static cvar_t *sv_recordInputs = NULL;
static cvar_t *sv_replayInputs = NULL;
static cvar_t *sv_refSeed = NULL;
static cvar_t *sv_refTrace = NULL;

static int ref_pendingSteps = 0;
static int ref_frameIndex = 0;		// completed game frames since map load
static int ref_lastSeed = 0;		// seed actually passed to GAME_INIT

/*
================================================================================
FNV-1a 32-bit state checksum
================================================================================
*/

static unsigned int Ref_Fnv1a( const byte *data, int len, unsigned int hash ) {
	int i;
	for ( i = 0; i < len; i++ ) {
		hash ^= data[i];
		hash *= 16777619u;
	}
	return hash;
}

static qboolean Ref_AllZero( const byte *data, int len ) {
	int i;
	for ( i = 0; i < len; i++ ) {
		if ( data[i] )
			return qfalse;
	}
	return qtrue;
}

// FNV-1a over: each entity's entityState_t + entityShared_t (skipping entities
// where both are all-zero), then each connected client's playerState_t.
static unsigned int Ref_Checksum( void ) {
	unsigned int hash = 2166136261u;
	int i;

	if ( sv.gentities ) {
		for ( i = 0; i < sv.num_entities; i++ ) {
			const sharedEntity_t *ent = SV_GentityNum( i );
			const byte *s = (const byte *)&ent->s;
			const byte *r = (const byte *)&ent->r;
			if ( Ref_AllZero( s, sizeof(entityState_t) ) && Ref_AllZero( r, sizeof(entityShared_t) ) )
				continue;
			hash = Ref_Fnv1a( s, sizeof(entityState_t), hash );
			hash = Ref_Fnv1a( r, sizeof(entityShared_t), hash );
		}
	}
	if ( svs.clients && sv.gameClients ) {
		for ( i = 0; i < sv_maxclients->integer; i++ ) {
			if ( svs.clients[i].state < CS_CONNECTED )
				continue;
			hash = Ref_Fnv1a( (const byte *)SV_GameClientNum( i ), sizeof(playerState_t), hash );
		}
	}
	return hash;
}

/*
================================================================================
Boundary trace ring buffer
================================================================================
*/

#define REF_TRACE_MAX 65536

typedef struct refTraceEnt_s {
	byte		dir;		// 0 = IN (engine->game), 1 = OUT (game->engine)
	int			cmd;		// game command / trap number
	intptr_t	args[8];
	intptr_t	ret;
} refTraceEnt_t;

static refTraceEnt_t	*ref_traceBuf = NULL;
static int				ref_traceCount = 0;
static qboolean			ref_traceOverflow = qfalse;

static qboolean Ref_TraceActive( void ) {
	if ( !sv_refTrace || !sv_refTrace->integer )
		return qfalse;
	if ( !ref_traceBuf ) {
		ref_traceBuf = (refTraceEnt_t *)calloc( REF_TRACE_MAX, sizeof(refTraceEnt_t) );
		if ( !ref_traceBuf )
			return qfalse;
	}
	return qtrue;
}

static int Ref_TraceReserve( void ) {
	if ( ref_traceCount >= REF_TRACE_MAX ) {
		ref_traceOverflow = qtrue;
		return -1;
	}
	return ref_traceCount++;
}

// engine -> game (VM_Call on the game VM); hooked from qcommon/vm.cpp
void SVRef_TraceVmCall( int callnum, intptr_t a0, intptr_t a1, intptr_t a2, intptr_t a3 ) {
	int idx;
	if ( !Ref_TraceActive() )
		return;
	idx = Ref_TraceReserve();
	if ( idx < 0 )
		return;
	ref_traceBuf[idx].dir = 0;
	ref_traceBuf[idx].cmd = callnum;
	ref_traceBuf[idx].args[0] = a0;
	ref_traceBuf[idx].args[1] = a1;
	ref_traceBuf[idx].args[2] = a2;
	ref_traceBuf[idx].args[3] = a3;
	ref_traceBuf[idx].args[4] = ref_traceBuf[idx].args[5] = ref_traceBuf[idx].args[6] = ref_traceBuf[idx].args[7] = 0;
	ref_traceBuf[idx].ret = 0;
}

// game -> engine: tracing wrapper around the real syscall dispatcher
intptr_t SV_GameSystemCalls( intptr_t *args ) {
	int			idx, i;
	intptr_t	ret;

	if ( !Ref_TraceActive() )
		return SV_GameSystemCalls_Real( args );

	idx = Ref_TraceReserve();
	if ( idx >= 0 ) {
		ref_traceBuf[idx].dir = 1;
		ref_traceBuf[idx].cmd = (int)args[0];
		for ( i = 0; i < 8; i++ )
			ref_traceBuf[idx].args[i] = args[i + 1];
		ref_traceBuf[idx].ret = 0;
	}
	ret = SV_GameSystemCalls_Real( args );
	if ( idx >= 0 )
		ref_traceBuf[idx].ret = ret;
	return ret;
}

/*
================================================================================
Recorder

File format: one text header line
    REFREC v1 map=<mapname> seed=<seed> fps=<sv_fps>\n
followed by little-endian binary records:
    { u32 frameIndex, u8 type, u8 clientNum, u16 lenOrPad, payload }
    type 1: payload = usercmd_t (engine sizeof), lenOrPad = 0
    type 2: payload = userinfo string bytes (not NUL terminated), lenOrPad = length
    type 3: no payload, lenOrPad = 0
================================================================================
*/

static fileHandle_t	ref_recFile = 0;
static qboolean		ref_inReplayExec = qfalse;
static qboolean		ref_recSeen[MAX_CLIENTS];	// type=2 already written for this client this recording

static void Ref_RecHeaderBytes( unsigned int frame, byte type, byte clientNum, unsigned short len ) {
	byte hdr[8];
	hdr[0] = (byte)( frame        & 0xff );
	hdr[1] = (byte)( (frame>>8)   & 0xff );
	hdr[2] = (byte)( (frame>>16)  & 0xff );
	hdr[3] = (byte)( (frame>>24)  & 0xff );
	hdr[4] = type;
	hdr[5] = clientNum;
	hdr[6] = (byte)( len        & 0xff );
	hdr[7] = (byte)( (len>>8)   & 0xff );
	FS_Write( hdr, sizeof(hdr), ref_recFile );
}

static void Ref_RecordStop( void ) {
	if ( ref_recFile ) {
		FS_FCloseFile( ref_recFile );
		ref_recFile = 0;
		Com_Printf( "REF RECORD END\n" );
	}
}

// NOTE: bot (NA_BOT) clients ARE recorded -- the input corpus is generated by
// botlib bots. The record/replay double-drive hazard only exists if both run
// simultaneously, which is hard-disabled in SVRef_MapSpawned.
void SVRef_RecordEnterWorld( client_t *cl ) {
	unsigned short len;
	if ( !ref_recFile )
		return;
	len = (unsigned short)strlen( cl->userinfo );
	Ref_RecHeaderBytes( (unsigned int)ref_frameIndex, 2, (byte)( cl - svs.clients ), len );
	FS_Write( cl->userinfo, len, ref_recFile );
	ref_recSeen[cl - svs.clients] = qtrue;
}

void SVRef_OnClientThink( client_t *cl, usercmd_t *cmd ) {
	if ( !ref_recFile || ref_inReplayExec )
		return;
	// bots never pass through SV_ClientEnterWorld (they enter game-side via
	// G_AddBot), so synthesize their type=2 record on their first cmd
	if ( !ref_recSeen[cl - svs.clients] )
		SVRef_RecordEnterWorld( cl );
	Ref_RecHeaderBytes( (unsigned int)ref_frameIndex, 1, (byte)( cl - svs.clients ), 0 );
	FS_Write( cmd, sizeof(usercmd_t), ref_recFile );
}

void SVRef_RecordDisconnect( client_t *cl ) {
	if ( !ref_recFile )
		return;
	if ( cl->state < CS_CONNECTED )
		return;
	Ref_RecHeaderBytes( (unsigned int)ref_frameIndex, 3, (byte)( cl - svs.clients ), 0 );
	ref_recSeen[cl - svs.clients] = qfalse;	// a later reconnect re-emits type=2
}

/*
================================================================================
Replayer
================================================================================
*/

static byte		*ref_rpBuf = NULL;		// FS_ReadFile buffer
static int		ref_rpLen = 0;
static int		ref_rpBodyOfs = 0;		// offset of first binary record
static int		ref_rpCursor = 0;
static int		ref_rpSeed = 0;
static qboolean	ref_rpLoaded = qfalse;
static qboolean	ref_rpActive = qfalse;
static qboolean	ref_fake[MAX_CLIENTS];

static void Ref_ReplayFree( void ) {
	if ( ref_rpBuf ) {
		FS_FreeFile( ref_rpBuf );
		ref_rpBuf = NULL;
	}
	ref_rpLen = ref_rpBodyOfs = ref_rpCursor = ref_rpSeed = 0;
	ref_rpLoaded = ref_rpActive = qfalse;
}

// called (lazily) from SVRef_GameSeed so the recorded seed is available for GAME_INIT
static void Ref_ReplayLoad( void ) {
	long	len;
	int		i;

	if ( ref_rpLoaded )
		return;

	len = FS_ReadFile( sv_replayInputs->string, (void **)&ref_rpBuf );
	if ( len <= 0 || !ref_rpBuf ) {
		Com_Printf( "REF WARN cannot read replay file '%s'\n", sv_replayInputs->string );
		ref_rpBuf = NULL;
		return;
	}
	ref_rpLen = (int)len;

	// parse the text header line
	for ( i = 0; i < ref_rpLen && ref_rpBuf[i] != '\n'; i++ )
		;
	if ( i >= ref_rpLen || Q_strncmp( (char *)ref_rpBuf, "REFREC v1 ", 10 ) ) {
		Com_Printf( "REF WARN replay file '%s' has bad header\n", sv_replayInputs->string );
		Ref_ReplayFree();
		return;
	}
	{
		char hdr[256];
		const char *p;
		Q_strncpyz( hdr, (char *)ref_rpBuf, (i + 1 < (int)sizeof(hdr)) ? i + 1 : (int)sizeof(hdr) );
		p = strstr( hdr, "seed=" );
		if ( p )
			ref_rpSeed = atoi( p + 5 );
	}
	ref_rpBodyOfs = i + 1;
	ref_rpCursor = ref_rpBodyOfs;
	ref_rpLoaded = qtrue;
	Com_Printf( "REF REPLAY LOADED file=%s bytes=%d seed=%d\n", sv_replayInputs->string, ref_rpLen, ref_rpSeed );
}

static void Ref_SpawnFake( int num, const char *userinfo ) {
	client_t	*cl;
	char		*denied;

	if ( num < 0 || num >= sv_maxclients->integer ) {
		Com_Printf( "REF WARN replay client %d out of range\n", num );
		return;
	}
	cl = &svs.clients[num];
	if ( cl->state != CS_FREE ) {
		Com_Printf( "REF WARN replay client slot %d not free\n", num );
		return;
	}

	Com_Memset( cl, 0, sizeof(*cl) );
	Q_strncpyz( cl->userinfo, userinfo, sizeof(cl->userinfo) );
	// NA_BOT: all network sends to this client become no-ops and it can never
	// be matched by real inbound traffic
	cl->netchan.remoteAddress.type = NA_BOT;
	cl->state = CS_CONNECTED;
	cl->lastPacketTime = cl->lastConnectTime = svs.time;

	// CRITICAL: isBot = qfalse so the game runs the human code path
	denied = GVM_ClientConnect( num, qtrue, qfalse );
	if ( denied ) {
		Com_Printf( "REF WARN replay client %d denied: %s\n", num, denied );
		cl->state = CS_FREE;
		return;
	}

	Q_strncpyz( cl->name, Info_ValueForKey( cl->userinfo, "name" ), sizeof(cl->name) );
	cl->rate = 100000;
	cl->snapshotMsec = 1000 / ( sv_fps->integer > 0 ? sv_fps->integer : 20 );
	cl->wishSnaps = sv_fps->integer;
	cl->gentity = SV_GentityNum( num );
	cl->gentity->s.number = num;
	cl->state = CS_ACTIVE;
	cl->deltaMessage = -1;
	cl->nextSnapshotTime = svs.time;

	GVM_ClientBegin( num );
	ref_fake[num] = qtrue;
	Com_Printf( "REF REPLAY CONNECT %d %s\n", num, cl->name );
}

static void Ref_DropFake( int num ) {
	client_t *cl;
	if ( num < 0 || num >= sv_maxclients->integer || !ref_fake[num] )
		return;
	GVM_ClientDisconnect( num );
	SV_SetUserinfo( num, "" );
	cl = &svs.clients[num];
	cl->state = CS_FREE;
	cl->name[0] = '\0';
	cl->gentity = NULL;
	ref_fake[num] = qfalse;
	Com_Printf( "REF REPLAY DISCONNECT %d\n", num );
}

// execute all recorded records whose frameIndex <= the frame about to run
static void Ref_ReplayAdvance( void ) {
	int i;

	if ( !ref_rpActive )
		return;

	while ( ref_rpCursor + 8 <= ref_rpLen ) {
		const byte		*p = ref_rpBuf + ref_rpCursor;
		unsigned int	frame = (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
		byte			type = p[4];
		int				clientNum = p[5];
		unsigned short	len = (unsigned short)( p[6] | (p[7] << 8) );
		int				payloadLen = ( type == 1 ) ? (int)sizeof(usercmd_t) : ( type == 2 ) ? len : 0;

		if ( frame > (unsigned int)ref_frameIndex )
			break;
		if ( ref_rpCursor + 8 + payloadLen > ref_rpLen ) {
			Com_Printf( "REF WARN truncated replay record, stopping replay\n" );
			ref_rpCursor = ref_rpLen;
			break;
		}
		ref_rpCursor += 8 + payloadLen;

		switch ( type ) {
		case 1:
			if ( ref_fake[clientNum] && svs.clients[clientNum].state == CS_ACTIVE ) {
				usercmd_t cmd;
				Com_Memcpy( &cmd, p + 8, sizeof(cmd) );
				ref_inReplayExec = qtrue;
				SV_ClientThink( &svs.clients[clientNum], &cmd );
				ref_inReplayExec = qfalse;
			}
			break;
		case 2: {
			char userinfo[MAX_INFO_STRING];
			int n = ( len < MAX_INFO_STRING - 1 ) ? len : MAX_INFO_STRING - 1;
			Com_Memcpy( userinfo, p + 8, n );
			userinfo[n] = '\0';
			Ref_SpawnFake( clientNum, userinfo );
			break;
		}
		case 3:
			Ref_DropFake( clientNum );
			break;
		default:
			Com_Printf( "REF WARN unknown replay record type %d, stopping replay\n", type );
			ref_rpCursor = ref_rpLen;
			break;
		}
	}

	if ( ref_rpCursor >= ref_rpLen ) {
		// recording exhausted: disconnect any remaining fake clients
		for ( i = 0; i < sv_maxclients->integer; i++ )
			Ref_DropFake( i );
		ref_rpActive = qfalse;
		Com_Printf( "REF REPLAY END\n" );
	}

	// keep fake clients from ever timing out
	for ( i = 0; i < sv_maxclients->integer; i++ ) {
		if ( ref_fake[i] )
			svs.clients[i].lastPacketTime = svs.time;
	}
}

/*
================================================================================
Frame gate / per-frame hooks
================================================================================
*/

// Called at the top of SV_Frame. Returns qfalse when the sim must not advance.
// When a step is granted, substitutes a forced fixed msec (n * 1000/sv_fps),
// decoupling the sim from the wall clock.
qboolean SVRef_FrameGate( int *msec ) {
	int fixed;

	if ( !sv_stepper || !sv_stepper->integer )
		return qtrue;

	if ( ref_pendingSteps <= 0 )
		return qfalse;

	fixed = 1000 / ( sv_fps->integer > 0 ? sv_fps->integer : 20 );
	*msec = fixed * ref_pendingSteps;
	ref_pendingSteps = 0;
	sv.timeResidual = 0;	// exact chunking: the sim loop runs exactly n fixed frames
	return qtrue;
}

// inside the sim loop, immediately before GVM_RunFrame
void SVRef_PreGameFrame( void ) {
	if ( Ref_TraceActive() ) {
		ref_traceCount = 0;
		ref_traceOverflow = qfalse;
	}
	Ref_ReplayAdvance();
}

// inside the sim loop, immediately after GVM_RunFrame
void SVRef_PostGameFrame( void ) {
	ref_frameIndex++;
	if ( sv_stepper && sv_stepper->integer )
		Com_Printf( "REF STEP n=%d t=%d ck=%08x\n", ref_frameIndex, sv.time, Ref_Checksum() );
}

/*
================================================================================
Console commands
================================================================================
*/

static void SVRef_Step_f( void ) {
	int n = ( Cmd_Argc() > 1 ) ? atoi( Cmd_Argv( 1 ) ) : 1;
	if ( n < 1 )
		n = 1;
	if ( !sv_stepper || !sv_stepper->integer )
		Com_Printf( "REF WARN ref_step while sv_stepper is 0\n" );
	ref_pendingSteps += n;
}

static void Ref_PrintHex( const byte *data, int len ) {
	static const char hexdig[] = "0123456789abcdef";
	char	buf[2048 + 1];
	int		i, n;

	while ( len > 0 ) {
		n = ( len > 1024 ) ? 1024 : len;
		for ( i = 0; i < n; i++ ) {
			buf[i * 2]     = hexdig[data[i] >> 4];
			buf[i * 2 + 1] = hexdig[data[i] & 0xf];
		}
		buf[n * 2] = '\0';
		Com_Printf( "%s", buf );
		data += n;
		len -= n;
	}
}

static void SVRef_Dump_f( void ) {
	int i;

	Com_Printf( "REF DUMP BEGIN n=%d\n", ref_frameIndex );
	if ( sv.gentities ) {
		for ( i = 0; i < sv.num_entities; i++ ) {
			const sharedEntity_t *ent = SV_GentityNum( i );
			if ( !ent->r.linked && Ref_AllZero( (const byte *)&ent->s, sizeof(entityState_t) ) )
				continue;
			Com_Printf( "REF E %d ", i );
			Ref_PrintHex( (const byte *)&ent->s, sizeof(entityState_t) );
			Ref_PrintHex( (const byte *)&ent->r, sizeof(entityShared_t) );
			Com_Printf( "\n" );
		}
	}
	if ( svs.clients && sv.gameClients ) {
		for ( i = 0; i < sv_maxclients->integer; i++ ) {
			if ( svs.clients[i].state < CS_CONNECTED )
				continue;
			Com_Printf( "REF P %d ", i );
			Ref_PrintHex( (const byte *)SV_GameClientNum( i ), sizeof(playerState_t) );
			Com_Printf( "\n" );
		}
	}
	Com_Printf( "REF DUMP END\n" );
}

static void SVRef_Trace_f( void ) {
	int i;

	for ( i = 0; i < ref_traceCount; i++ ) {
		const refTraceEnt_t *e = &ref_traceBuf[i];
		if ( e->dir == 0 ) {
			Com_Printf( "REF T %d IN %d %lld %lld %lld %lld\n", i, e->cmd,
				(long long)e->args[0], (long long)e->args[1], (long long)e->args[2], (long long)e->args[3] );
		} else {
			Com_Printf( "REF T %d OUT %d %lld %lld %lld %lld %lld %lld %lld %lld ret=%lld\n", i, e->cmd,
				(long long)e->args[0], (long long)e->args[1], (long long)e->args[2], (long long)e->args[3],
				(long long)e->args[4], (long long)e->args[5], (long long)e->args[6], (long long)e->args[7],
				(long long)e->ret );
		}
	}
	if ( ref_traceOverflow )
		Com_Printf( "REF T OVERFLOW\n" );
	Com_Printf( "REF TRACE END\n" );
}

/*
================================================================================
Lifecycle
================================================================================
*/

qboolean SVRef_ForceLegacy( void ) {
	if ( !sv_refTrace )
		return qfalse;	// not initialised yet
	return (qboolean)( sv_refTrace->integer || sv_stepper->integer ||
		sv_recordInputs->string[0] || sv_replayInputs->string[0] );
}

int SVRef_GameSeed( int normalSeed ) {
	int seed = normalSeed;

	if ( sv_replayInputs && sv_replayInputs->string[0] ) {
		Ref_ReplayLoad();
		if ( ref_rpLoaded && ref_rpSeed )
			seed = ref_rpSeed;
	}
	if ( sv_refSeed && sv_refSeed->integer )
		seed = sv_refSeed->integer;

	ref_lastSeed = seed;
	return seed;
}

void SVRef_MapSpawned( const char *mapname ) {
	if ( !sv_refTrace )
		return;	// SVRef_Init never ran

	ref_frameIndex = 0;
	ref_pendingSteps = 0;
	Com_Memset( ref_fake, 0, sizeof(ref_fake) );

	// recorder
	Ref_RecordStop();
	Com_Memset( ref_recSeen, 0, sizeof(ref_recSeen) );
	if ( sv_recordInputs->string[0] && sv_replayInputs->string[0] ) {
		// recording while replaying would double-drive: replayed cmds would be
		// re-recorded. We never run both at once, so hard-disable the recorder.
		Com_Printf( "REF WARN sv_recordInputs ignored because sv_replayInputs is set\n" );
	} else if ( sv_recordInputs->string[0] ) {
		ref_recFile = FS_FOpenFileWrite( sv_recordInputs->string );
		if ( !ref_recFile ) {
			Com_Printf( "REF WARN cannot open record file '%s'\n", sv_recordInputs->string );
		} else {
			const char *hdr = va( "REFREC v1 map=%s seed=%d fps=%d\n", mapname, ref_lastSeed, sv_fps->integer );
			FS_Write( hdr, (int)strlen( hdr ), ref_recFile );
			Com_Printf( "REF RECORD BEGIN file=%s seed=%d\n", sv_recordInputs->string, ref_lastSeed );
		}
	}

	// replayer
	if ( sv_replayInputs->string[0] ) {
		Ref_ReplayLoad();	// normally already loaded by SVRef_GameSeed
		if ( ref_rpLoaded ) {
			ref_rpCursor = ref_rpBodyOfs;
			ref_rpActive = qtrue;
		}
	}

	if ( SVRef_ForceLegacy() ) {
		Com_Printf( "REF READY map=%s seed=%d fps=%d es=%d er=%d ps=%d cmd=%d\n",
			mapname, ref_lastSeed, sv_fps->integer,
			(int)sizeof(entityState_t), (int)sizeof(entityShared_t),
			(int)sizeof(playerState_t), (int)sizeof(usercmd_t) );
	}
}

void SVRef_ServerShutdown( void ) {
	Ref_RecordStop();
	Ref_ReplayFree();
	Com_Memset( ref_fake, 0, sizeof(ref_fake) );
	ref_pendingSteps = 0;
}

void SVRef_Init( void ) {
	sv_stepper = Cvar_Get( "sv_stepper", "0", 0, "Referee: only advance server frames granted via ref_step" );
	sv_recordInputs = Cvar_Get( "sv_recordInputs", "", 0, "Referee: record client inputs to this file at map load" );
	sv_replayInputs = Cvar_Get( "sv_replayInputs", "", 0, "Referee: replay client inputs from this file at map load" );
	sv_refSeed = Cvar_Get( "sv_refSeed", "0", 0, "Referee: substitute randomSeed for GAME_INIT when nonzero" );
	sv_refTrace = Cvar_Get( "sv_refTrace", "0", 0, "Referee: trace engine<->game boundary crossings per frame" );

	Cmd_AddCommand( "ref_step", SVRef_Step_f, "Referee: grant n server frames (default 1)" );
	Cmd_AddCommand( "ref_dump", SVRef_Dump_f, "Referee: dump entity/player state as hex" );
	Cmd_AddCommand( "ref_trace", SVRef_Trace_f, "Referee: dump the boundary trace ring buffer" );
}
