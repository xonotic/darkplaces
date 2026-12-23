// sv_mvdemo.c: server-side multiview demo recorder
//
// Writes one file per recording in the MVD1 format (doc/mvdemo/00-format.md):
// an ordinary DarkPlaces demo (the "base stream", what an omniscient observer
// receives) with extra records flagged DEMOMSG_CLIENT_TO_SERVER, which stock
// engines skip. Design and hook list: doc/mvdemo/01-engine-recorder.md.
//
// Hard rule: while not recording (sv_mvdemo_client == NULL) nothing here
// changes what real clients receive.

#include "quakedef.h"
#include "sv_mvdemo.h"
#include "csprogs.h"
#include "prvm_cmds.h"
#include <time.h>
#include <errno.h>

#define MVD_MAGIC                 "MVD1"
#define MVD_FOOTER_MAGIC          "1DVM"
#define MVD_VERSION_MAJOR         1
#define MVD_VERSION_MINOR         0
#define MVD_MAX_SVC               NET_MAXMESSAGE            // 65536, base record payload limit
#define MVD_MAX_RECORD_PAYLOAD    (NET_MAXMESSAGE + 64)     // 65600, MVD record payload limit
#define MVD_WRITEBUF_SIZE         (256 * 1024)
#define MVD_FLUSH_THRESHOLD       (64 * 1024)
#define MVD_FLUSH_INTERVAL        1.0                       // seconds of host.realtime
#define MVD_IDX_PER_RECORD        4000
#define MVD_REL_MAX               (256 * 1024)
#define MVD_UNREL_MAX             (1024 * 1024)
#define MVD_UNREL_IN_DGRAM        (NET_MAXMESSAGE / 2)      // 32768, mirrors maxsize/2 in SV_SendClientDatagram
#define MVD_PRIV_MAX              (NET_MAXMESSAGE - 64)     // 65472
#define MVD_POV_ENTRY_MAX         2048                      // >= 1627, 00-format.md 5.2
#define MVD_LIST_HEADER           15                        // "MVD1" type tick time flags count(u8)
#define MVD_PATH_BUDGET           120                       // whole relative path incl. "_NN" suffix
#define MVD_KEY_MAX_ENTITY_PARTS  64                        // entity batches per keyframe
#define MVD_KEY_HEADER            20                        // "MVD1" type key_id tick time part kflags
#define MVD_OWNER_KINDS           4                         // viewmodelforclient, exteriormodeltoclient, drawonlytoclient, nodrawtoclient
#define MVD_OWNERS_MAX_ENTRIES    13116                     // floor((65600 - 16) / 5), 00-format.md 5.7

#define MVD_HDR_CSPROGS_EMBEDDED  1
#define MVD_HDR_OMNISCIENT        2

#define MVD_LIST_FULL             1
#define MVD_LIST_CONT             2

// POV fieldbits (00-format.md 5.2)
#define MVD_POV_ORIGIN            0x0001
#define MVD_POV_VIEWOFS           0x0002
#define MVD_POV_VANGLE            0x0004
#define MVD_POV_VELOCITY          0x0008
#define MVD_POV_PUNCHANGLE        0x0010
#define MVD_POV_PUNCHVECTOR       0x0020
#define MVD_POV_POVFLAGS          0x0040
#define MVD_POV_DAMAGE            0x0080
#define MVD_POV_STATS             0x0100
#define MVD_POV_VIEWENT           0x0200
#define MVD_POV_ENTRYFULL         0x8000
#define MVD_POV_STATEBITS         (MVD_POV_ORIGIN | MVD_POV_VIEWOFS | MVD_POV_VANGLE | MVD_POV_VELOCITY | MVD_POV_PUNCHANGLE | MVD_POV_PUNCHVECTOR | MVD_POV_POVFLAGS | MVD_POV_STATS | MVD_POV_VIEWENT)

// POVFLAGS
#define MVD_PF_ONGROUND           1
#define MVD_PF_INWATER            2
#define MVD_PF_SNAP               4
#define MVD_PF_BOT                8
#define MVD_PF_BEGUN              16

// ROSTER events and cflags (00-format.md 5.3)
#define MVD_RE_STATE              0
#define MVD_RE_CONNECT            1
#define MVD_RE_DISCONNECT         2
#define MVD_RE_CHANGE             3
#define MVD_RC_BOT                1
#define MVD_RC_BEGUN              2
#define MVD_RC_OBSERVER           4

// PRIV channels
#define MVD_PRIV_RELIABLE         0
#define MVD_PRIV_LOST             2

#define MVD_HAVE_GLOBAL(x) (prog->loaded && prog->globaloffsets.x >= 0)

enum { MVD_HDR = 0x01, MVD_POV, MVD_ROSTER, MVD_PRIV, MVD_KEY, MVD_IDX, MVD_OWNERS, MVD_FOOTER = 0x7F };

static cvar_t sv_mvdemo = {CF_SERVER, "sv_mvdemo", "0", "1 = record a multiview demo of every map (starts at the end of map load, or once sv_mvdemo_minplayers humans are in); setting it to 0 does not stop a running recording, use mvdemo_stop"};
static cvar_t sv_mvdemo_keyframe_interval = {CF_SERVER, "sv_mvdemo_keyframe_interval", "5", "seconds between multiview demo keyframes (seek points), 1 to 60"};
static cvar_t sv_mvdemo_dir = {CF_SERVER, "sv_mvdemo_dir", "demos/mv", "directory (relative to the game directory) for multiview demos; serve it by HTTP to let players download them (sv_mvdemo_url)"};
static cvar_t sv_mvdemo_nameformat = {CF_SERVER, "sv_mvdemo_nameformat", "%Y-%m-%d_%H-%M-%S", "strftime format of the date part of multiview demo file names (<date>_<map>_<matchid>.dem)"};
static cvar_t sv_mvdemo_framedivisor = {CF_SERVER, "sv_mvdemo_framedivisor", "1", "record every Nth server frame into multiview demos (1 to 8), latched at start"};
static cvar_t sv_mvdemo_omniscient = {CF_SERVER, "sv_mvdemo_omniscient", "-1", "1 = the multiview recorder ignores drawonlytoclient/nodrawtoclient/viewmodelforclient (sees every player's private entities); 0 = apply them with the recorder as viewer; -1 = auto: 1 only if the server progs define MVDemo_RecorderJoin and the global sv_mvdemo_recorder"};
static cvar_t sv_mvdemo_minplayers = {CF_SERVER, "sv_mvdemo_minplayers", "1", "sv_mvdemo 1 waits until at least this many human players have joined before it starts recording (0 = start at map load)"};
static cvar_t sv_mvdemo_partdir = {CF_SERVER, "sv_mvdemo_partdir", "demos/mv-recording", "directory (relative to the game directory) holding multiview demos while they are recorded (<name>.<hex>.part, moved to sv_mvdemo_dir when complete); must not be sv_mvdemo_dir or inside it, and must not be served by a web server"};
static cvar_t sv_mvdemo_maxage = {CF_SERVER, "sv_mvdemo_maxage", "0", "delete multiview demos (sv_mvdemo_dir) and leftover .part files (sv_mvdemo_partdir) older than this many days when a recording starts or on mvdemo_prune (0 = keep forever); also the demo lifetime announced to players"};
static cvar_t sv_mvdemo_maxsize = {CF_SERVER, "sv_mvdemo_maxsize", "1000", "stop a multiview demo cleanly when it reaches this many MiB (0 = unlimited)"};

client_t *sv_mvdemo_client;
int sv_mvdemo_recorder_entnum;
qbool sv_mvdemo_omniscient_effective;
qbool mvd_wants_start;

typedef struct mvd_keyentry_s
{
	unsigned int tick;
	float time;
	unsigned long long offset;
}
mvd_keyentry_t;

// byte buffer that may only be split into records at bounds[]
typedef struct mvd_chunkbuf_s
{
	sizebuf_t sb;                   // allowoverflow: QC MSG_ONE writes to R go straight in
	int *bounds;                    // offsets where a record may start
	int numbounds, maxbounds;
	qbool overflowed;               // an engine append did not fit
	const char *name;
}
mvd_chunkbuf_t;

// one POV sample; also the delta reference
typedef struct mvd_povstate_s
{
	float origin[3];
	float view_ofs[3];
	float v_angle[3];
	short velocity[3];
	float punchangle[3];
	float punchvector[3];
	unsigned short povflags;
	unsigned short viewent;
	int stats[MAX_CL_STATS];
}
mvd_povstate_t;

typedef struct mvd_slot_s
{
	// identity, captured this frame
	unsigned short generation;
	qbool haspov;
	// delta coding
	qbool written_valid;                // written is the reference for (slot, written_generation)
	unsigned short written_generation;
	mvd_povstate_t written;             // last emitted
	mvd_povstate_t pending;             // latest capture
	// events accumulated since the last written tick
	float dmg_take, dmg_save;           // summed increases, clamped at write
	float dmg_origin[3];
	qbool dmg_pending, snap_pending;
	float dmg_take_seen, dmg_save_seen; // edict values left after the previous frame's client loop
	// roster reference
	qbool r_active;
	unsigned short r_generation;
	unsigned char r_cflags, r_colors;
	float r_team;
	char r_name[MAX_SCOREBOARDNAME];
	// side-effect-free clientdata weapon model cache
	char weaponmodel[MAX_QPATH];
	int weaponmodelindex;
	// private bytes of this tick
	sizebuf_t priv;                     // grown lazily up to MVD_PRIV_MAX
	unsigned short priv_generation;     // generation at the first append this tick
	qbool priv_overflowed;
	// bytes of an occupant that left during this frame (slot reused in the same frame)
	sizebuf_t orphan;
	unsigned short orphan_generation;
	qbool orphan_valid, orphan_overflowed;
}
mvd_slot_t;

typedef struct mvd_state_s
{
	qbool active;                   // file open, tees on
	qbool in_frame;                 // inside SV_MVDemo_Frame (re-entrancy guard)
	qbool stop_requested;
	qbool first_tick;
	qbool start_pending;            // name reserved, file opened at the top of the next SV_SendClientMessages
	qbool autostart_armed;          // sv_mvdemo 1 waiting for sv_mvdemo_minplayers
	qbool write_failed;             // short write seen: never write again
	qbool omniscient;               // effective sv_mvdemo_omniscient, latched at start
	double stop_at;                 // deferred stop time (sv.time), 0 = end of next frame
	char path[MAX_QPATH];           // final name, the file only gets it at the stop
	char partpath[MAX_QPATH * 2 + 32]; // name while recording: <partdir>/<name of path>.<hex>.part (never a .dem: not downloadable, not listed)
	char dir[MAX_QPATH];            // sv_mvdemo_dir latched at start
	char partdir[MAX_QPATH];        // sv_mvdemo_partdir latched at start
	char matchid[64];
	char pending_matchid[64];
	qfile_t *file;
	unsigned char *wbuf;
	int wbufsize;
	int wfill;
	int wsafe;                      // wbuf offset after the last base record
	unsigned long long flushed;     // bytes already written to the file
	double lastflush;
	client_t *rec;                  // recorder pseudo client (never in svs.clients)
	int R;                          // recorder edict number
	int framedivisor;               // latched sv_mvdemo_framedivisor
	float keyframe_interval;        // latched, clamped sv_mvdemo_keyframe_interval
	unsigned int tick, framecounter;
	float lasttime, start_time;
	double starttime_real;          // host.realtime at start (status)
	mvd_keyentry_t *keys;
	int numkeys, maxkeys;
	mvd_chunkbuf_t rel;             // reliable bytes of the base stream (MSG_ALL, bprint, bytes QC addressed to R)
	mvd_chunkbuf_t unrel;           // unreliable broadcast bytes (sv.datagram flushes)
	sizebuf_t keyrel;               // bytes QC addresses to R while a keyframe is built
	sizebuf_t privscratch;          // tee mode 2 MSG_ONE target, emptied after every builtin
	qbool inkey;                    // a keyframe is being built
	qbool key_requested;            // QC "keyframe": force a full tick
	double nextkeytime;             // sv.time of the next keyframe tick
	func_t joinfunc;                // QC MVDemo_RecorderJoin or 0
	qbool joinpending;              // call joinfunc at the next tick
	int maxclients;                 // svs.maxclients at start
	mvd_slot_t *slots;
	char recweaponmodel[MAX_QPATH]; // silent clientdata weapon model cache of R
	int recweaponmodelindex;
	// keyframes (01-engine-recorder.md section 11.2)
	client_t *key;                  // keyframe pseudo client, re-initialised for every keyframe
	unsigned int key_id;            // id of the next keyframe
	unsigned char *keybuf;          // complete KEY records of the keyframe being built
	int keyfill, keymax;
	int keyparts;                   // parts in keybuf
	int keylastflag;                // keybuf offset of the kflags byte of the last part, -1 = none
	// OWNERS (01-engine-recorder.md section 6.5)
	unsigned short *owner;          // [kind * MAX_EDICTS + entnum], last state written
	unsigned char *ownerchanged;    // [entnum] bit per kind changed since the last written tick
	int ownerend;                   // entnums >= ownerend have no owner and no pending change
	// stats
	double cpu_acc, cpu_max;
	unsigned int cpu_frames;
	double key_cpu_last, key_cpu_max;
	int key_bytes_last, key_bytes_max, key_parts_last;
}
mvd_state_t;

static mvd_state_t mvd;
static unsigned short mvd_generation[MAX_SCOREBOARD];   // survives maps; 0 = never connected
static mempool_t *mvd_mempool;
static char mvd_lastpath[MAX_QPATH * 2 + 32];
static unsigned long long mvd_lastsize;    // bytes of the last closed file, 0 = unknown
// The DGRAM buffer has room past MVD_MAX_SVC: the CSQC entity writer
// (sv_ents_csqc.c) lets a SendEntity write past its maxsize and then rolls
// the message back. Without the headroom SZ_GetSpace's overflow clears the
// buffer, the entity bytes land at offset 0 and the rollback keeps them,
// so the record would start with raw entity data (00-format.md 5.5: every
// part is a run of whole svc messages).
#define MVD_DGRAM_BUFSIZE         (2 * NET_MAXMESSAGE)
static unsigned char mvd_dgram_buf[MVD_DGRAM_BUFSIZE];
static unsigned char mvd_part_buf[NET_MAXMESSAGE];
static unsigned char mvd_body_buf[MVD_MAX_RECORD_PAYLOAD];
static const float mvd_zeroangles[3] = {0, 0, 0};

extern cvar_t hostname;

static void MVD_StopNow(qbool allowqc);

/*
=============================================================================

Buffered writer. wbuf only ever holds complete records, so a crash leaves at
most a partial record written by the OS, never half a record of ours.

Periodic flushes stop after the last base record in wbuf (wsafe): a file cut
by a crash then ends with a base record. Stock engines' demo readers leave
the previous length in place when the length read hits EOF, so a file ending
right after a multiview (bit 31) record would make them skip past EOF
forever instead of stopping.

=============================================================================
*/

static unsigned long long MVD_Offset(void)
{
	return mvd.flushed + (unsigned long long)mvd.wfill;
}

// writes wbuf[0, upto) to the file and keeps the rest
static void MVD_FlushUpTo(int upto)
{
	fs_offset_t written;
	if (!mvd.file || mvd.write_failed || upto <= 0)
	{
		if (upto == mvd.wfill)
			mvd.lastflush = host.realtime;
		return;
	}
	written = FS_Write(mvd.file, mvd.wbuf, upto);
	if (written > 0)
		mvd.flushed += (unsigned long long)written;
	if (written != (fs_offset_t)upto)
	{
		// the caller stops the recording (MVD_StopNow only closes the file now)
		mvd.write_failed = true;
		Con_Printf(CON_ERROR "mvdemo: write to %s failed\n", mvd.partpath);
		mvd.wfill = mvd.wsafe = 0;
		return;
	}
	memmove(mvd.wbuf, mvd.wbuf + upto, mvd.wfill - upto);
	mvd.wfill -= upto;
	mvd.wsafe = max(0, mvd.wsafe - upto);
	mvd.lastflush = host.realtime;
	// a buffer grown for a large keyframe is not kept
	if (mvd.wbufsize > MVD_WRITEBUF_SIZE && mvd.wfill <= MVD_WRITEBUF_SIZE / 2)
	{
		mvd.wbuf = (unsigned char *)Mem_Realloc(mvd_mempool, mvd.wbuf, MVD_WRITEBUF_SIZE);
		mvd.wbufsize = MVD_WRITEBUF_SIZE;
	}
}

// everything (stop)
static void MVD_Flush(void)
{
	MVD_FlushUpTo(mvd.wfill);
}

static void MVD_MaybeFlush(void)
{
	if (mvd.wfill >= MVD_FLUSH_THRESHOLD || host.realtime - mvd.lastflush >= MVD_FLUSH_INTERVAL)
		MVD_FlushUpTo(mvd.wsafe);
}

// makes room for n contiguous bytes; false if the file is unusable
static qbool MVD_Reserve(int n)
{
	if (!mvd.file || mvd.write_failed)
		return false;
	if (mvd.wfill + n > mvd.wbufsize)
		MVD_FlushUpTo(mvd.wsafe);
	if (mvd.write_failed)
		return false;
	if (mvd.wfill + n > mvd.wbufsize)
	{
		// multiview records after the last base record that do not leave
		// room (a large keyframe): grow rather than end the file on them
		int newsize = mvd.wbufsize;
		while (mvd.wfill + n > newsize)
			newsize *= 2;
		mvd.wbuf = (unsigned char *)Mem_Realloc(mvd_mempool, mvd.wbuf, newsize);
		mvd.wbufsize = newsize;
	}
	return true;
}

static void MVD_Put(const void *data, int n)
{
	memcpy(mvd.wbuf + mvd.wfill, data, n);
	mvd.wfill += n;
}

// writes [len|flag][angles][payload] as one unit
static qbool MVD_WriteRecord(qbool c2s, const float *angles, const void *payload, int len)
{
	int i;
	unsigned char header[16];
	union { float f; unsigned int i; } u;
	if (c2s ? (len < 5 || len > MVD_MAX_RECORD_PAYLOAD) : (len < 1 || len > MVD_MAX_SVC))
	{
		Con_Printf(CON_ERROR "mvdemo: internal error: refusing to write a %s record of %i bytes\n", c2s ? "multiview" : "base", len);
		return false;
	}
	if (!MVD_Reserve(16 + len))
		return false;
	StoreLittleLong(header, (unsigned int)len | (c2s ? DEMOMSG_CLIENT_TO_SERVER : 0u));
	for (i = 0;i < 3;i++)
	{
		u.f = angles ? angles[i] : 0.0f;
		StoreLittleLong(header + 4 + i * 4, u.i);
	}
	MVD_Put(header, 16);
	MVD_Put(payload, len);
	if (!c2s)
		mvd.wsafe = mvd.wfill;
	return true;
}

static void MVD_WriteBaseRecord(const unsigned char *data, int len)
{
	prvm_prog_t *prog = SVVM_prog;
	const float *angles = mvd_zeroangles;
	if (mvd.R > 0 && mvd.R < prog->num_edicts && !PRVM_EDICT_NUM(mvd.R)->free)
		angles = PRVM_serveredictvector(PRVM_EDICT_NUM(mvd.R), v_angle);
	MVD_WriteRecord(false, angles, data, len);
}

static sizebuf_t mvd_body;

// starts an MVD record body ("MVD1" + type) in mvd_body_buf
static sizebuf_t *MVD_BeginBody(int type)
{
	mvd_body.data = mvd_body_buf;
	mvd_body.maxsize = sizeof(mvd_body_buf);
	mvd_body.cursize = 0;
	mvd_body.allowoverflow = false;
	mvd_body.overflowed = false;
	SZ_Write(&mvd_body, (const unsigned char *)MVD_MAGIC, 4);
	MSG_WriteByte(&mvd_body, type);
	return &mvd_body;
}

static qbool MVD_EndBody(sizebuf_t *b)
{
	return MVD_WriteRecord(true, mvd_zeroangles, b->data, b->cursize);
}

static void MVD_WriteU64(sizebuf_t *b, unsigned long long v)
{
	MSG_WriteLong(b, (int)(unsigned int)(v & 0xFFFFFFFFu));
	MSG_WriteLong(b, (int)(unsigned int)(v >> 32));
}

// copies complete multiview records (a keyframe) into the write buffer
static void MVD_WriteBlock(const unsigned char *data, int len)
{
	if (len <= 0 || !MVD_Reserve(len))
		return;
	MVD_Put(data, len);
}

/*
=============================================================================

Keyframe records. A keyframe is assembled in keybuf and only reaches the file
when it is complete, so an error (or a Host_Error longjmp) in the middle of a
keyframe never leaves a run of KEY parts without LAST in the file.

=============================================================================
*/

static void MVD_KeyReserve(int n)
{
	if (mvd.keyfill + n <= mvd.keymax)
		return;
	if (!mvd.keymax)
		mvd.keymax = 256 * 1024;
	while (mvd.keyfill + n > mvd.keymax)
		mvd.keymax *= 2;
	mvd.keybuf = (unsigned char *)(mvd.keybuf ? Mem_Realloc(mvd_mempool, mvd.keybuf, mvd.keymax) : Mem_Alloc(mvd_mempool, mvd.keymax));
}

// one KEY part (00-format.md 5.5) carrying len svc bytes
static void MVD_KeyPart(const unsigned char *svc, int len)
{
	unsigned char *p;
	int L = MVD_KEY_HEADER + len;
	if (len < 1 || len > MVD_MAX_SVC)
	{
		if (len > MVD_MAX_SVC)
			Con_Printf(CON_ERROR "mvdemo: internal error: keyframe part of %i bytes\n", len);
		return;
	}
	MVD_KeyReserve(16 + L);
	p = mvd.keybuf + mvd.keyfill;
	StoreLittleLong(p, (unsigned int)L | DEMOMSG_CLIENT_TO_SERVER);
	memset(p + 4, 0, 12);                       // angles 0
	p += 16;
	memcpy(p, MVD_MAGIC, 4);
	p[4] = MVD_KEY;
	StoreLittleLong(p + 5, mvd.key_id);
	StoreLittleLong(p + 9, mvd.tick);
	{
		union { float f; unsigned int i; } u;
		u.f = (float)sv.time;
		StoreLittleLong(p + 13, u.i);
	}
	StoreLittleShort(p + 17, (unsigned short)mvd.keyparts);
	p[19] = 0;
	memcpy(p + MVD_KEY_HEADER, svc, len);
	mvd.keylastflag = mvd.keyfill + 16 + 19;
	mvd.keyfill += 16 + L;
	mvd.keyparts++;
}

/*
=============================================================================

Chunk buffers (01-engine-recorder.md section 7)

=============================================================================
*/

static void MVD_ChunkInit(mvd_chunkbuf_t *cb, int cap, const char *name)
{
	memset(cb, 0, sizeof(*cb));
	cb->sb.data = (unsigned char *)Mem_Alloc(mvd_mempool, cap);
	cb->sb.maxsize = cap;
	cb->sb.allowoverflow = true;
	cb->maxbounds = 256;
	cb->bounds = (int *)Mem_Alloc(mvd_mempool, cb->maxbounds * sizeof(int));
	cb->name = name;
}

static void MVD_ChunkFree(mvd_chunkbuf_t *cb)
{
	if (cb->sb.data)
		Mem_Free(cb->sb.data);
	if (cb->bounds)
		Mem_Free(cb->bounds);
	memset(cb, 0, sizeof(*cb));
}

static void MVD_ChunkClear(mvd_chunkbuf_t *cb)
{
	SZ_Clear(&cb->sb);
	cb->sb.overflowed = false;
	cb->overflowed = false;
	cb->numbounds = 0;
}

static qbool MVD_ChunkOverflowed(const mvd_chunkbuf_t *cb)
{
	return cb->overflowed || cb->sb.overflowed;
}

static void MVD_ChunkAddBound(mvd_chunkbuf_t *cb, int pos)
{
	if (cb->numbounds && cb->bounds[cb->numbounds - 1] == pos)
		return;
	if (cb->numbounds == cb->maxbounds)
	{
		cb->maxbounds *= 2;
		cb->bounds = (int *)Mem_Realloc(mvd_mempool, cb->bounds, cb->maxbounds * sizeof(int));
	}
	cb->bounds[cb->numbounds++] = pos;
}

// appends one or more complete messages; never a partial write
static void MVD_ChunkAppend(mvd_chunkbuf_t *cb, const unsigned char *data, int len)
{
	if (len <= 0 || MVD_ChunkOverflowed(cb))
		return;
	if (cb->sb.cursize + len > cb->sb.maxsize)
	{
		cb->overflowed = true;
		Con_DPrintf("mvdemo: %s overflow (%i + %i bytes)\n", cb->name, cb->sb.cursize, len);
		return;
	}
	MVD_ChunkAddBound(cb, cb->sb.cursize);
	SZ_Write(&cb->sb, data, len);
	MVD_ChunkAddBound(cb, cb->sb.cursize);
}

// packs the buffer from offset 'from' on into base records split only at
// bounds; drops it whole (with a warning) on overflow or when one segment
// exceeds a record. Clears the buffer.
static void MVD_ChunkWriteRecords(mvd_chunkbuf_t *cb, int from)
{
	int i, start, last, p, n, numrecs;
	// greedy packing: two consecutive records always exceed MVD_MAX_SVC together
	int recstart[2 * MVD_UNREL_MAX / MVD_MAX_SVC + 2], recend[2 * MVD_UNREL_MAX / MVD_MAX_SVC + 2];
	if (MVD_ChunkOverflowed(cb))
	{
		Con_Printf(CON_WARN "mvdemo: %s overflow, dropped %i bytes this tick\n", cb->name, cb->sb.cursize);
		MVD_ChunkClear(cb);
		return;
	}
	if (from >= cb->sb.cursize)
	{
		MVD_ChunkClear(cb);
		return;
	}
	// greedy packing over the split points from < bounds < cursize
	numrecs = 0;
	start = last = from;
	for (i = 0;i <= cb->numbounds;i++)
	{
		p = i < cb->numbounds ? cb->bounds[i] : cb->sb.cursize;
		if (p <= last || p > cb->sb.cursize)
			continue;
		if (p - start > MVD_MAX_SVC)
		{
			if (last == start || numrecs >= (int)(sizeof(recstart) / sizeof(recstart[0])))
			{
				Con_Printf(CON_WARN "mvdemo: %s has an unsplittable segment over %i bytes, dropped %i bytes this tick\n", cb->name, MVD_MAX_SVC, cb->sb.cursize);
				MVD_ChunkClear(cb);
				return;
			}
			recstart[numrecs] = start;
			recend[numrecs++] = last;
			start = last;
			if (p - start > MVD_MAX_SVC)
			{
				Con_Printf(CON_WARN "mvdemo: %s has an unsplittable segment over %i bytes, dropped %i bytes this tick\n", cb->name, MVD_MAX_SVC, cb->sb.cursize);
				MVD_ChunkClear(cb);
				return;
			}
		}
		last = p;
	}
	if (last > start)
	{
		recstart[numrecs] = start;
		recend[numrecs++] = last;
	}
	for (n = 0;n < numrecs;n++)
		MVD_WriteBaseRecord(cb->sb.data + recstart[n], recend[n] - recstart[n]);
	MVD_ChunkClear(cb);
}

// moves whole unreliable chunks into the DGRAM while it stays within
// MVD_UNREL_IN_DGRAM (in order); returns the offset of the first chunk left
static int MVD_UnrelIntoDgram(sizebuf_t *msg)
{
	mvd_chunkbuf_t *cb = &mvd.unrel;
	int i, from = 0, p;
	if (MVD_ChunkOverflowed(cb))
		return 0;   // dropped whole by MVD_ChunkWriteRecords
	for (i = 0;i < cb->numbounds;i++)
	{
		p = cb->bounds[i];
		if (p <= from)
			continue;
		if (p > cb->sb.cursize || msg->cursize + (p - from) > MVD_UNREL_IN_DGRAM)
			break;
		SZ_Write(msg, cb->sb.data + from, p - from);
		from = p;
	}
	return from;
}

/// QC MSG_ONE target when msg_entity is the recorder entity
sizebuf_t *SV_MVDemo_RecorderReliable(void)
{
	return mvd.inkey ? &mvd.keyrel : &mvd.rel.sb;
}

/// a complete message addressed to the recorder entity (sprint, centerprint, stuffcmd)
void SV_MVDemo_RecorderAppend(const unsigned char *data, int len)
{
	if (!mvd.active)
		return;
	if (mvd.inkey)
	{
		if (mvd.keyrel.overflowed || mvd.keyrel.cursize + len > mvd.keyrel.maxsize)
			mvd.keyrel.overflowed = true;
		else
			SZ_Write(&mvd.keyrel, data, len);
	}
	else
		MVD_ChunkAppend(&mvd.rel, data, len);
}

/// tee B and the global reliable writers (bprint, lightstyle)
void SV_MVDemo_GlobalReliable(const unsigned char *data, int len)
{
	if (mvd.active)
		MVD_ChunkAppend(&mvd.rel, data, len);
}

/// tee A: one sv.datagram flush
void SV_MVDemo_GlobalUnreliable(const unsigned char *data, int len)
{
	if (mvd.active)
		MVD_ChunkAppend(&mvd.unrel, data, len);
}

/*
=============================================================================

Private (per slot) bytes (01-engine-recorder.md section 9)

=============================================================================
*/

int SV_MVDemo_TeeMode(void)
{
	prvm_prog_t *prog = SVVM_prog;
	int mode;
	if (!mvd.active || !MVD_HAVE_GLOBAL(sv_mvdemo_tee))
		return 0;
	mode = (int)PRVM_serverglobalfloat(sv_mvdemo_tee);
	return (mode == 1 || mode == 2) ? mode : 0;
}

sizebuf_t *SV_MVDemo_PrivScratch(void)
{
	SZ_Clear(&mvd.privscratch);
	mvd.privscratch.overflowed = false;
	return &mvd.privscratch;
}

static void MVD_SlotFreeBuffers(mvd_slot_t *s)
{
	if (s->priv.data)
		Mem_Free(s->priv.data);
	if (s->orphan.data)
		Mem_Free(s->orphan.data);
	memset(&s->priv, 0, sizeof(s->priv));
	memset(&s->orphan, 0, sizeof(s->orphan));
}

/// bytes addressed to one player outside the broadcast buffers
void SV_MVDemo_PrivAppend(int slot, const unsigned char *data, int len)
{
	mvd_slot_t *s;
	int newsize;
	if (!mvd.active || slot < 0 || slot >= mvd.maxclients || len <= 0)
		return;
	s = mvd.slots + slot;
	if (s->priv.cursize == 0 && !s->priv_overflowed)
		s->priv_generation = mvd_generation[slot];
	if (s->priv_overflowed)
		return;
	if (s->priv.cursize + len > MVD_PRIV_MAX)
	{
		s->priv_overflowed = true;
		s->priv.cursize = 0;
		return;
	}
	if (s->priv.cursize + len > s->priv.maxsize)
	{
		newsize = s->priv.maxsize ? s->priv.maxsize : 1024;
		while (newsize < s->priv.cursize + len)
			newsize *= 2;
		if (newsize > MVD_PRIV_MAX)
			newsize = MVD_PRIV_MAX;
		s->priv.data = (unsigned char *)(s->priv.data ? Mem_Realloc(mvd_mempool, s->priv.data, newsize) : Mem_Alloc(mvd_mempool, newsize));
		s->priv.maxsize = newsize;
	}
	memcpy(s->priv.data + s->priv.cursize, data, len);
	s->priv.cursize += len;
}

/// SV_ConnectClient: a new occupant in this slot (also when not recording)
void SV_MVDemo_OnConnect(int slot)
{
	mvd_slot_t *s;
	sizebuf_t tmp;
	if (slot < 0 || slot >= MAX_SCOREBOARD)
		return;
	if (!++mvd_generation[slot])
		mvd_generation[slot] = 1;
	if (!mvd.active || slot >= mvd.maxclients)
		return;
	s = mvd.slots + slot;
	if (!s->priv.cursize && !s->priv_overflowed)
		return;
	// bytes for the previous occupant: no record may be written mid-frame,
	// keep them for the orphan record of the next tick
	if (s->orphan_valid)
		Con_DPrintf("mvdemo: slot %i reused twice in one frame, dropped %i private bytes\n", slot, s->orphan.cursize);
	tmp = s->orphan;
	s->orphan = s->priv;
	s->priv = tmp;
	s->orphan_generation = s->priv_generation;
	s->orphan_overflowed = s->priv_overflowed;
	s->orphan_valid = true;
	s->priv.cursize = 0;
	s->priv_overflowed = false;
}

/*
=============================================================================

Part writer: batches svc messages into records of at most MVD_MAX_SVC bytes,
starting a new record only between messages. At file start the batches are
base records.

=============================================================================
*/

typedef struct mvd_partwriter_s
{
	sizebuf_t sb;
	qbool key;      // batches are KEY parts (else base records)
	qbool failed;   // a single message did not fit an empty batch
}
mvd_partwriter_t;

static void MVD_PartBegin(mvd_partwriter_t *w)
{
	memset(w, 0, sizeof(*w));
	w->sb.data = mvd_part_buf;
	w->sb.maxsize = MVD_MAX_SVC;
}

static void MVD_PartEmit(mvd_partwriter_t *w)
{
	if (w->sb.cursize > 0)
	{
		if (w->key)
			MVD_KeyPart(w->sb.data, w->sb.cursize);
		else
			MVD_WriteBaseRecord(w->sb.data, w->sb.cursize);
	}
	w->sb.cursize = 0;
}

// makes sure the next n bytes fit into the current batch; false if they never can
static qbool MVD_PartNeed(mvd_partwriter_t *w, int n)
{
	if (n > w->sb.maxsize)
	{
		w->failed = true;
		return false;
	}
	if (w->sb.cursize + n > w->sb.maxsize)
		MVD_PartEmit(w);
	return true;
}

static void MVD_PartEnd(mvd_partwriter_t *w)
{
	MVD_PartEmit(w);
}

static void MVD_PartStufftext(mvd_partwriter_t *w, const char *text)
{
	if (MVD_PartNeed(w, 2 + (int)strlen(text)))
	{
		MSG_WriteByte(&w->sb, svc_stufftext);
		MSG_WriteString(&w->sb, text);
	}
}

// svc_clientdata as R's own client would receive it, computed without side effects
static void MVD_WriteRecorderClientdata(sizebuf_t *msg, int *stats)
{
	prvm_prog_t *prog = SVVM_prog;
	prvm_edict_t *ent = PRVM_EDICT_NUM(mvd.R);
	int bits;
	vec3_t punchvector;
	SV_ComputeClientdata(ent, mvd.recweaponmodel, &mvd.recweaponmodelindex, false, stats, &bits, punchvector);
	VM_SV_UpdateCustomStats(mvd.rec, ent, NULL, stats);
	SV_WriteClientdataPayload(msg, ent, stats, bits, punchvector);
}

// worst case svc_clientdata size for DP5..DP8 (bits, punch, punchvector, velocity, items, ...)
#define MVD_CLIENTDATA_MAXSIZE 128

// join-state stream (00-format.md 6.2 items 1-7), the stream a client
// connecting now would receive, minus Curl_SendRequirements
static qbool MVD_WriteJoinState(mvd_partwriter_t *w)
{
	prvm_prog_t *prog = SVVM_prog;
	char text[MAX_INPUTLINE];
	const char *s;
	int i, n, stats[MAX_CL_STATS];
	prvm_edict_t *R = PRVM_EDICT_NUM(mvd.R);

	// 1. cosmetic server print (sv_main.c SV_SendServerinfo)
	dpsnprintf(text, sizeof(text), "\nServer: %s (progs %i crc)\n", engineversion, prog->filecrc);
	if (MVD_PartNeed(w, 2 + (int)strlen(text)))
	{
		MSG_WriteByte(&w->sb, svc_print);
		MSG_WriteString(&w->sb, text);
	}

	// 2. csqc info, then SV_InitCmd exactly as SV_SendServerinfo does
	if (sv.csqc_progname[0])
	{
		dpsnprintf(text, sizeof(text), "csqc_progname %s\n", sv.csqc_progname);
		MVD_PartStufftext(w, text);
		dpsnprintf(text, sizeof(text), "csqc_progsize %i\n", sv.csqc_progsize);
		MVD_PartStufftext(w, text);
		dpsnprintf(text, sizeof(text), "csqc_progcrc %i\n", sv.csqc_progcrc);
		MVD_PartStufftext(w, text);
		if ((s = PRVM_GetString(prog, PRVM_serverglobalstring(SV_InitCmd))))
		{
			dpsnprintf(text, sizeof(text), "%s\n", s);
			MVD_PartStufftext(w, text);
		}
	}

	// 3.
	MVD_PartStufftext(w, "cl_serverextension_download 2\n");

	// 4. serverinfo with the current precache lists; measure it first so it
	// never straddles two records
	s = PRVM_GetString(prog, PRVM_serveredictstring(prog->edicts, message));
	n = 1 + 4 + 1 + 1 + (int)strlen(s) + 1 + 1 + 1;
	for (i = 1;i < MAX_MODELS && sv.model_precache[i][0];i++)
		n += (int)strlen(sv.model_precache[i]) + 1;
	for (i = 1;i < MAX_SOUNDS && sv.sound_precache[i][0];i++)
		n += (int)strlen(sv.sound_precache[i]) + 1;
	if (MVD_PartNeed(w, n))
	{
		MSG_WriteByte(&w->sb, svc_serverinfo);
		MSG_WriteLong(&w->sb, Protocol_NumberForEnum(sv.protocol));
		MSG_WriteByte(&w->sb, svs.maxclients);
		if (!coop.integer && deathmatch.integer)
			MSG_WriteByte(&w->sb, GAME_DEATHMATCH);
		else
			MSG_WriteByte(&w->sb, GAME_COOP);
		MSG_WriteString(&w->sb, s);
		for (i = 1;i < MAX_MODELS && sv.model_precache[i][0];i++)
			MSG_WriteString(&w->sb, sv.model_precache[i]);
		MSG_WriteByte(&w->sb, 0);
		for (i = 1;i < MAX_SOUNDS && sv.sound_precache[i][0];i++)
			MSG_WriteString(&w->sb, sv.sound_precache[i]);
		MSG_WriteByte(&w->sb, 0);
	}

	// 5. cdtrack, setview R, signonnum 1
	if (MVD_PartNeed(w, 3 + 3 + 2))
	{
		MSG_WriteByte(&w->sb, svc_cdtrack);
		MSG_WriteByte(&w->sb, (int)PRVM_serveredictfloat(prog->edicts, sounds));
		MSG_WriteByte(&w->sb, (int)PRVM_serveredictfloat(prog->edicts, sounds));
		MSG_WriteByte(&w->sb, svc_setview);
		MSG_WriteShort(&w->sb, mvd.R);
		MSG_WriteByte(&w->sb, svc_signonnum);
		MSG_WriteByte(&w->sb, 1);
	}

	// 6. signon buffer, a batch of its own
	MVD_PartEmit(w);
	if (sv.signon.cursize > 0 && MVD_PartNeed(w, sv.signon.cursize))
		SZ_Write(&w->sb, sv.signon.data, sv.signon.cursize);
	MVD_PartEmit(w);

	// 7. spawn block (sv_user.c SV_Spawn_f)
	if (MVD_PartNeed(w, 2 + 5))
	{
		MSG_WriteByte(&w->sb, svc_signonnum);
		MSG_WriteByte(&w->sb, 2);
		MSG_WriteByte(&w->sb, svc_time);
		MSG_WriteFloat(&w->sb, sv.time);
	}
	for (i = 0;i < svs.maxclients;i++)
	{
		client_t *client = svs.clients + i;
		qbool named;
		if (!client->active)
			continue;
		// what the live stream has broadcast so far (SV_UpdateToReliableMessages ran
		// just before this tick): the old_* fields. A connecting client's name is
		// never broadcast while it is still "unconnected" (SV_Name), so neither is
		// it here; its frags (-666) and colors are.
		named = strcmp(client->old_name, "unconnected") != 0;
		if (MVD_PartNeed(w, (named ? 2 + (int)strlen(client->old_name) + 1 : 0) + 4 + 3))
		{
			if (named)
			{
				MSG_WriteByte(&w->sb, svc_updatename);
				MSG_WriteByte(&w->sb, i);
				MSG_WriteString(&w->sb, client->old_name);
			}
			MSG_WriteByte(&w->sb, svc_updatefrags);
			MSG_WriteByte(&w->sb, i);
			MSG_WriteShort(&w->sb, client->old_frags);
			MSG_WriteByte(&w->sb, svc_updatecolors);
			MSG_WriteByte(&w->sb, i);
			MSG_WriteByte(&w->sb, client->old_colors);
		}
	}
	for (i = 0;i < MAX_LIGHTSTYLES;i++)
	{
		if (sv.lightstyles[i][0] && MVD_PartNeed(w, 2 + (int)strlen(sv.lightstyles[i]) + 1))
		{
			MSG_WriteByte(&w->sb, svc_lightstyle);
			MSG_WriteByte(&w->sb, (char)i);
			MSG_WriteString(&w->sb, sv.lightstyles[i]);
		}
	}
	if (MVD_PartNeed(w, 4 * 6 + 1 + 3 * 4 + MVD_CLIENTDATA_MAXSIZE + 2))
	{
		MSG_WriteByte(&w->sb, svc_updatestat);
		MSG_WriteByte(&w->sb, STAT_TOTALSECRETS);
		MSG_WriteLong(&w->sb, (int)PRVM_serverglobalfloat(total_secrets));
		MSG_WriteByte(&w->sb, svc_updatestat);
		MSG_WriteByte(&w->sb, STAT_TOTALMONSTERS);
		MSG_WriteLong(&w->sb, (int)PRVM_serverglobalfloat(total_monsters));
		MSG_WriteByte(&w->sb, svc_updatestat);
		MSG_WriteByte(&w->sb, STAT_SECRETS);
		MSG_WriteLong(&w->sb, (int)PRVM_serverglobalfloat(found_secrets));
		MSG_WriteByte(&w->sb, svc_updatestat);
		MSG_WriteByte(&w->sb, STAT_MONSTERS);
		MSG_WriteLong(&w->sb, (int)PRVM_serverglobalfloat(killed_monsters));
		MSG_WriteByte(&w->sb, svc_setangle);
		MSG_WriteAngle(&w->sb, PRVM_serveredictvector(R, angles)[0], sv.protocol);
		MSG_WriteAngle(&w->sb, PRVM_serveredictvector(R, angles)[1], sv.protocol);
		MSG_WriteAngle(&w->sb, 0, sv.protocol);
		MVD_WriteRecorderClientdata(&w->sb, stats);
		MSG_WriteByte(&w->sb, svc_signonnum);
		MSG_WriteByte(&w->sb, 3);
	}
	MVD_PartEnd(w);
	return !w->failed && !mvd.write_failed;
}

/*
=============================================================================

Tick side records: POV, ROSTER, PRIV (00-format.md 5.2-5.4)

=============================================================================
*/

// a list record (POV, ROSTER) that is continued with CONT when it is full
typedef struct mvd_listwriter_s
{
	int type;
	int flags;          // MVD_LIST_FULL or 0
	int countsize;      // 1 (POV) or 2 (ROSTER)
	int count;          // entries in the current record
	int maxcount;
	qbool open;         // a record body is being filled
	qbool written;      // at least one record was written this tick
	unsigned int tick;
	float time;
}
mvd_listwriter_t;

static void MVD_ListOpen(mvd_listwriter_t *lw)
{
	sizebuf_t *b = MVD_BeginBody(lw->type);
	MSG_WriteLong(b, (int)lw->tick);
	MSG_WriteFloat(b, lw->time);
	MSG_WriteByte(b, lw->flags);
	if (lw->countsize == 2)
		MSG_WriteShort(b, 0);
	else
		MSG_WriteByte(b, 0);
	lw->count = 0;
	lw->open = true;
}

static void MVD_ListEmit(mvd_listwriter_t *lw, qbool cont)
{
	// flags right after tick and time, count right after the flags
	mvd_body_buf[13] = (unsigned char)(lw->flags | (cont ? MVD_LIST_CONT : 0));
	if (lw->countsize == 2)
		StoreLittleShort(mvd_body_buf + 14, (unsigned short)lw->count);
	else
		mvd_body_buf[14] = (unsigned char)lw->count;
	MVD_EndBody(&mvd_body);
	lw->open = false;
	lw->written = true;
}

static void MVD_ListBegin(mvd_listwriter_t *lw, int type, qbool full, int countsize, int maxcount)
{
	memset(lw, 0, sizeof(*lw));
	lw->type = type;
	lw->flags = full ? MVD_LIST_FULL : 0;
	lw->countsize = countsize;
	lw->maxcount = maxcount;
	lw->tick = mvd.tick;
	lw->time = (float)sv.time;
}

// appends n entries (len bytes) that must stay in one record
static void MVD_ListAdd(mvd_listwriter_t *lw, const unsigned char *data, int len, int n)
{
	if (lw->open && (mvd_body.cursize + len > MVD_MAX_RECORD_PAYLOAD || lw->count + n > lw->maxcount))
		MVD_ListEmit(lw, true);
	if (!lw->open)
		MVD_ListOpen(lw);
	SZ_Write(&mvd_body, data, len);
	lw->count += n;
}

// writes the last record; a FULL list is written even when empty
static void MVD_ListEnd(mvd_listwriter_t *lw)
{
	if (!lw->open && !lw->written && (lw->flags & MVD_LIST_FULL))
		MVD_ListOpen(lw);
	if (lw->open)
		MVD_ListEmit(lw, false);
}

static void MVD_PutVec(sizebuf_t *b, const float *v)
{
	MSG_WriteFloat(b, v[0]);
	MSG_WriteFloat(b, v[1]);
	MSG_WriteFloat(b, v[2]);
}

// stats block (00-format.md 5.2.1): every non-zero stat (full) or every changed one
static void MVD_WriteStatsBlock(sizebuf_t *b, const int *cur, const int *ref, qbool full)
{
	int i, n = 0, prev = -1, g, code, v;
	int countpos = b->cursize;
	MSG_WriteShort(b, 0);
	for (i = 0;i < MAX_CL_STATS;i++)
	{
		v = cur[i];
		if (full ? v == 0 : v == ref[i])
			continue;
		if (v == 0)
			code = 0;
		else if (v >= 1 && v <= 255)
			code = 1;
		else if (v >= -32768 && v <= 32767)
			code = 2;
		else
			code = 3;
		g = i - prev - 1;
		if (g <= 62)
			MSG_WriteByte(b, (g << 2) | code);
		else
		{
			MSG_WriteByte(b, (63 << 2) | code);
			MSG_WriteByte(b, i);
		}
		switch (code)
		{
		case 1: MSG_WriteByte(b, v); break;
		case 2: MSG_WriteShort(b, v); break;
		case 3: MSG_WriteLong(b, v); break;
		default: break;
		}
		prev = i;
		n++;
	}
	StoreLittleShort(b->data + countpos, (unsigned short)n);
}

/// reads every player's view state before the client loop consumes
/// dmg_take/dmg_save/fixangle (01-engine-recorder.md section 8.2)
void SV_MVDemo_CapturePOV(void)
{
	prvm_prog_t *prog = SVVM_prog;
	int slot, i, bits;
	vec3_t pv;
	float dt, ds, take, save, v;
	if (!mvd.active || mvd.in_frame)
		return;
	for (slot = 0;slot < mvd.maxclients;slot++)
	{
		client_t *client = svs.clients + slot;
		mvd_slot_t *s = mvd.slots + slot;
		prvm_edict_t *ent = PRVM_EDICT_NUM(slot + 1);
		mvd_povstate_t *p = &s->pending;
		s->generation = mvd_generation[slot];
		s->haspov = client->active && (client->begun || client->clientconnectcalled) && !ent->free;
		if (!s->haspov)
			continue;
		VectorCopy(PRVM_serveredictvector(ent, origin), p->origin);
		VectorCopy(PRVM_serveredictvector(ent, view_ofs), p->view_ofs);
		if (PRVM_serveredictfloat(ent, fixangle))
		{
			// the content of the svc_setangle the player's own client gets
			VectorCopy(PRVM_serveredictvector(ent, angles), p->v_angle);
			s->snap_pending = true;
		}
		else if (client->fixangle_angles_set)
		{
			// client physics (SV_Physics_ClientEntity*) already moved a
			// fixangle into the client_t; the svc_setangle goes out with the
			// next datagram. Bots never send one, so nothing would ever clear
			// the flag: consume it here (no live code reads it for a bot).
			VectorCopy(client->fixangle_angles, p->v_angle);
			s->snap_pending = true;
			if (!client->netconnection)
				client->fixangle_angles_set = false;
		}
		else
			VectorCopy(PRVM_serveredictvector(ent, v_angle), p->v_angle);
		for (i = 0;i < 3;i++)
		{
			v = PRVM_serveredictvector(ent, velocity)[i];
			if (!(v == v))
				v = 0;   // NaN
			v = (float)floor(bound(-32768.0f, v, 32767.0f) + 0.5f);
			p->velocity[i] = (short)bound(-32768.0f, v, 32767.0f);
		}
		VectorCopy(PRVM_serveredictvector(ent, punchangle), p->punchangle);
		VectorCopy(PRVM_serveredictvector(ent, punchvector), p->punchvector);
		p->povflags = 0;
		if ((int)PRVM_serveredictfloat(ent, flags) & FL_ONGROUND)
			p->povflags |= MVD_PF_ONGROUND;
		if (PRVM_serveredictfloat(ent, waterlevel) >= 2)
			p->povflags |= MVD_PF_INWATER;
		if (!client->netconnection)
			p->povflags |= MVD_PF_BOT;
		if (client->begun)
			p->povflags |= MVD_PF_BEGUN;
		// validated by SV_UpdateToReliableMessages just before; slot+1 unless QC set .clientcamera
		p->viewent = (unsigned short)(client->clientcamera > 0 ? client->clientcamera : slot + 1);
		SV_ComputeClientdata(ent, s->weaponmodel, &s->weaponmodelindex, false, p->stats, &bits, pv);
		VM_SV_UpdateCustomStats(mvd.rec, ent, NULL, p->stats);

		// damage: peek, never clear; count only the increase since what the
		// engine left after the previous frame's client loop
		take = PRVM_serveredictfloat(ent, dmg_take);
		save = PRVM_serveredictfloat(ent, dmg_save);
		dt = take - s->dmg_take_seen;
		if (dt < 0)
			dt = take;   // QC reset the field
		ds = save - s->dmg_save_seen;
		if (ds < 0)
			ds = save;
		if (dt > 0 || ds > 0)
		{
			prvm_edict_t *other = PRVM_PROG_TO_EDICT(PRVM_serveredictedict(ent, dmg_inflictor));
			s->dmg_take += dt;
			s->dmg_save += ds;
			s->dmg_pending = true;
			for (i = 0;i < 3;i++)
				s->dmg_origin[i] = PRVM_serveredictvector(other, origin)[i] + 0.5f * (PRVM_serveredictvector(other, mins)[i] + PRVM_serveredictvector(other, maxs)[i]);
		}
		s->dmg_take_seen = take;
		s->dmg_save_seen = save;
	}
}

// after the client loop (also on frames that write no tick): what the loop
// left in dmg_take/dmg_save is the reference for the next capture
static void MVD_ResyncDamageSeen(void)
{
	prvm_prog_t *prog = SVVM_prog;
	int slot;
	for (slot = 0;slot < mvd.maxclients;slot++)
	{
		mvd_slot_t *s = mvd.slots + slot;
		prvm_edict_t *ent = PRVM_EDICT_NUM(slot + 1);
		if (svs.clients[slot].active && !ent->free)
		{
			s->dmg_take_seen = PRVM_serveredictfloat(ent, dmg_take);
			s->dmg_save_seen = PRVM_serveredictfloat(ent, dmg_save);
		}
		else
			s->dmg_take_seen = s->dmg_save_seen = 0;
	}
}

static int MVD_DamageByte(float v)
{
	if (!(v > 0))
		return 0;
	return v >= 255 ? 255 : (int)v;
}

// POV records of this tick (01-engine-recorder.md section 8.3)
static void MVD_WritePOV(qbool tickfull)
{
	mvd_listwriter_t lw;
	unsigned char entrybuf[MVD_POV_ENTRY_MAX];
	sizebuf_t e;
	int slot, i, bits;
	qbool full;
	unsigned short povflags;

	MVD_ListBegin(&lw, MVD_POV, tickfull, 1, 255);
	for (slot = 0;slot < mvd.maxclients;slot++)
	{
		mvd_slot_t *s = mvd.slots + slot;
		mvd_povstate_t *p = &s->pending, *w = &s->written;
		if (!s->haspov)
		{
			s->written_valid = false;
			s->dmg_pending = s->snap_pending = false;
			s->dmg_take = s->dmg_save = 0;
			continue;
		}
		full = tickfull || !s->written_valid || s->written_generation != s->generation;
		povflags = p->povflags | (s->snap_pending ? MVD_PF_SNAP : 0);
		bits = 0;
		if (full)
			bits = MVD_POV_STATEBITS | MVD_POV_ENTRYFULL;
		else
		{
			if (memcmp(p->origin, w->origin, sizeof(p->origin)))
				bits |= MVD_POV_ORIGIN;
			if (memcmp(p->view_ofs, w->view_ofs, sizeof(p->view_ofs)))
				bits |= MVD_POV_VIEWOFS;
			if (memcmp(p->v_angle, w->v_angle, sizeof(p->v_angle)))
				bits |= MVD_POV_VANGLE;
			if (memcmp(p->velocity, w->velocity, sizeof(p->velocity)))
				bits |= MVD_POV_VELOCITY;
			if (memcmp(p->punchangle, w->punchangle, sizeof(p->punchangle)))
				bits |= MVD_POV_PUNCHANGLE;
			if (memcmp(p->punchvector, w->punchvector, sizeof(p->punchvector)))
				bits |= MVD_POV_PUNCHVECTOR;
			if (povflags != w->povflags)
				bits |= MVD_POV_POVFLAGS;
			if (memcmp(p->stats, w->stats, sizeof(p->stats)))
				bits |= MVD_POV_STATS;
			if (p->viewent != w->viewent)
				bits |= MVD_POV_VIEWENT;
		}
		if (s->dmg_pending)
			bits |= MVD_POV_DAMAGE;
		if (!bits)
			continue;

		memset(&e, 0, sizeof(e));
		e.data = entrybuf;
		e.maxsize = sizeof(entrybuf);
		MSG_WriteByte(&e, slot);
		MSG_WriteShort(&e, s->generation);
		MSG_WriteShort(&e, bits);
		if (bits & MVD_POV_ORIGIN)
			MVD_PutVec(&e, p->origin);
		if (bits & MVD_POV_VIEWOFS)
			MVD_PutVec(&e, p->view_ofs);
		if (bits & MVD_POV_VANGLE)
			MVD_PutVec(&e, p->v_angle);
		if (bits & MVD_POV_VELOCITY)
			for (i = 0;i < 3;i++)
				MSG_WriteShort(&e, p->velocity[i]);
		if (bits & MVD_POV_PUNCHANGLE)
			MVD_PutVec(&e, p->punchangle);
		if (bits & MVD_POV_PUNCHVECTOR)
			MVD_PutVec(&e, p->punchvector);
		if (bits & MVD_POV_POVFLAGS)
			MSG_WriteShort(&e, povflags);
		if (bits & MVD_POV_DAMAGE)
		{
			MSG_WriteByte(&e, MVD_DamageByte(s->dmg_save));
			MSG_WriteByte(&e, MVD_DamageByte(s->dmg_take));
			MVD_PutVec(&e, s->dmg_origin);
		}
		if (bits & MVD_POV_STATS)
			MVD_WriteStatsBlock(&e, p->stats, w->stats, full);
		if (bits & MVD_POV_VIEWENT)
			MSG_WriteShort(&e, p->viewent);
		MVD_ListAdd(&lw, e.data, e.cursize, 1);

		*w = *p;
		w->povflags = povflags;
		s->written_valid = true;
		s->written_generation = s->generation;
		s->dmg_pending = s->snap_pending = false;
		s->dmg_take = s->dmg_save = 0;
	}
	MVD_ListEnd(&lw);
}

// one ROSTER entry
static int MVD_RosterEntry(unsigned char *buf, int bufsize, int slot, int event, unsigned short gen, int cflags, int colors, float team, const char *name)
{
	sizebuf_t e;
	memset(&e, 0, sizeof(e));
	e.data = buf;
	e.maxsize = bufsize;
	MSG_WriteByte(&e, slot);
	MSG_WriteByte(&e, event);
	MSG_WriteShort(&e, gen);
	MSG_WriteByte(&e, cflags);
	MSG_WriteByte(&e, colors);
	MSG_WriteFloat(&e, team);
	MSG_WriteString(&e, name);
	return e.cursize;
}

// ROSTER diff (01-engine-recorder.md section 10.1)
static void MVD_WriteRoster(qbool tickfull)
{
	prvm_prog_t *prog = SVVM_prog;
	mvd_listwriter_t lw;
	unsigned char buf[2 * (10 + MAX_SCOREBOARDNAME)];
	int slot, len, cflags, colors;
	float team;
	unsigned short gen;
	qbool active;

	MVD_ListBegin(&lw, MVD_ROSTER, tickfull, 2, 510);
	for (slot = 0;slot < mvd.maxclients;slot++)
	{
		client_t *client = svs.clients + slot;
		mvd_slot_t *s = mvd.slots + slot;
		prvm_edict_t *ent = PRVM_EDICT_NUM(slot + 1);
		active = client->active;
		gen = mvd_generation[slot];
		cflags = colors = 0;
		team = 0;
		if (active)
		{
			if (!client->netconnection)
				cflags |= MVD_RC_BOT;
			if (client->begun)
				cflags |= MVD_RC_BEGUN;
			if (client->frags == -666)
				cflags |= MVD_RC_OBSERVER;
			colors = client->colors & 0xFF;
			if (!ent->free)
				team = PRVM_serveredictfloat(ent, team);
		}
		if (tickfull)
		{
			if (active)
			{
				len = MVD_RosterEntry(buf, sizeof(buf), slot, MVD_RE_STATE, gen, cflags, colors, team, client->name);
				MVD_ListAdd(&lw, buf, len, 1);
			}
		}
		else
		{
			len = 0;
			if (s->r_active && (!active || s->r_generation != gen))
				len += MVD_RosterEntry(buf, sizeof(buf), slot, MVD_RE_DISCONNECT, s->r_generation, 0, 0, 0, "");
			if (active && (!s->r_active || s->r_generation != gen))
				len += MVD_RosterEntry(buf + len, sizeof(buf) - len, slot, MVD_RE_CONNECT, gen, cflags, colors, team, client->name);
			else if (active && (cflags != s->r_cflags || colors != s->r_colors || memcmp(&team, &s->r_team, sizeof(team)) || strcmp(client->name, s->r_name)))
				len += MVD_RosterEntry(buf, sizeof(buf), slot, MVD_RE_CHANGE, gen, cflags, colors, team, client->name);
			if (len)
				MVD_ListAdd(&lw, buf, len, (s->r_active && active && s->r_generation != gen) ? 2 : 1);
		}
		s->r_active = active;
		s->r_generation = gen;
		s->r_cflags = (unsigned char)cflags;
		s->r_colors = (unsigned char)colors;
		s->r_team = team;
		dp_strlcpy(s->r_name, active ? client->name : "", sizeof(s->r_name));
	}
	MVD_ListEnd(&lw);
}

static void MVD_WritePrivRecord(int slot, unsigned short gen, const sizebuf_t *data, qbool lost)
{
	sizebuf_t *b = MVD_BeginBody(MVD_PRIV);
	MSG_WriteLong(b, (int)mvd.tick);
	MSG_WriteFloat(b, (float)sv.time);
	MSG_WriteByte(b, slot);
	MSG_WriteShort(b, gen);
	MSG_WriteByte(b, lost ? MVD_PRIV_LOST : MVD_PRIV_RELIABLE);
	if (!lost)
		SZ_Write(b, data->data, data->cursize);
	MVD_EndBody(b);
}

// PRIV records of this tick, slot ascending, the departed occupant first
static void MVD_WritePriv(void)
{
	int slot;
	for (slot = 0;slot < mvd.maxclients;slot++)
	{
		mvd_slot_t *s = mvd.slots + slot;
		if (s->orphan_valid)
		{
			if (s->orphan_overflowed || s->orphan.cursize)
			{
				if (s->orphan_overflowed)
					Con_Printf(CON_WARN "mvdemo: private bytes of slot %i exceeded %i bytes this tick, recorded as lost\n", slot, MVD_PRIV_MAX);
				MVD_WritePrivRecord(slot, s->orphan_generation, &s->orphan, s->orphan_overflowed);
			}
			s->orphan.cursize = 0;
			s->orphan_valid = s->orphan_overflowed = false;
		}
		if (s->priv_overflowed || s->priv.cursize)
		{
			if (s->priv_overflowed)
				Con_Printf(CON_WARN "mvdemo: private bytes of slot %i exceeded %i bytes this tick, recorded as lost\n", slot, MVD_PRIV_MAX);
			MVD_WritePrivRecord(slot, s->priv_generation, &s->priv, s->priv_overflowed);
			s->priv.cursize = 0;
			s->priv_overflowed = false;
		}
	}
}

/*
=============================================================================

OWNERS (01-engine-recorder.md section 6.5, 00-format.md 5.7)

=============================================================================
*/

// the four owner fields of a legacy entity as the recorder pass left them
static void MVD_OwnerFields(const entity_state_t *s, unsigned short *v)
{
	v[0] = s->viewmodelforclient;
	v[1] = s->exteriormodelforclient;
	v[2] = s->drawonlytoclient;
	v[3] = s->nodrawtoclient;
}

// step 5b: diff against mvd.owner right after the recorder's entity pass,
// while sv.sententitiesmark is still the recorder's mark
static void MVD_ComputeOwners(void)
{
	prvm_prog_t *prog = SVVM_prog;
	int n, k, end, newend = 0;
	unsigned short cur[MVD_OWNER_KINDS];
	static const unsigned short zero[MVD_OWNER_KINDS] = {0, 0, 0, 0};
	const unsigned short *v;
	const entity_state_t *s;

	end = max(prog->num_edicts, mvd.ownerend);
	if (end > MAX_EDICTS)
		end = MAX_EDICTS;
	for (n = 1;n < end;n++)
	{
		v = zero;
		if (n < prog->num_edicts && (s = sv.sendentitiesindex[n]) && s->active == ACTIVE_NETWORK && sv.sententities[n] == sv.sententitiesmark)
		{
			MVD_OwnerFields(s, cur);
			v = cur;
		}
		for (k = 0;k < MVD_OWNER_KINDS;k++)
		{
			if (mvd.owner[k * MAX_EDICTS + n] != v[k])
			{
				mvd.owner[k * MAX_EDICTS + n] = v[k];
				mvd.ownerchanged[n] |= 1 << k;
			}
			if (v[k] || mvd.ownerchanged[n])
				newend = n + 1;
		}
	}
	mvd.ownerend = newend;
}

// step 10: the changes since the last tick, or every non-zero pair on full ticks
static void MVD_WriteOwners(qbool tickfull)
{
	mvd_listwriter_t lw;
	unsigned char e[5];
	int n, k;
	unsigned short o;

	MVD_ListBegin(&lw, MVD_OWNERS, tickfull, 2, MVD_OWNERS_MAX_ENTRIES);
	for (n = 1;n < mvd.ownerend;n++)
	{
		if (!tickfull && !mvd.ownerchanged[n])
			continue;
		for (k = 0;k < MVD_OWNER_KINDS;k++)
		{
			o = mvd.owner[k * MAX_EDICTS + n];
			if (tickfull ? !o : !(mvd.ownerchanged[n] & (1 << k)))
				continue;
			StoreLittleShort(e, (unsigned short)n);
			e[2] = (unsigned char)k;
			StoreLittleShort(e + 3, o);
			MVD_ListAdd(&lw, e, 5, 1);
		}
		mvd.ownerchanged[n] = 0;
	}
	MVD_ListEnd(&lw);
}

/*
=============================================================================

File naming

=============================================================================
*/

static void MVD_SanitizeName(char *s)
{
	for (;*s;s++)
		if (!((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '.' || *s == '_' || *s == '-'))
			*s = '_';
}

// false if a component of dir (no trailing '/') ends in '.' or ' ' or holds
// a '~': Windows drops trailing dots and spaces ("demos/mv." is "demos/mv")
// and has 8.3 short names ("DEMOS~1"), the text comparison of MVD_PathInDir
// would not see those aliases; also rejects "." (the whole game directory)
static qbool MVD_DirComponentsOk(const char *dir)
{
	const char *p;
	for (p = dir;*p;p++)
	{
		if (*p == '~')
			return false;
		if ((*p == '.' || *p == ' ') && (!p[1] || p[1] == '/'))
			return false;
	}
	return true;
}

// cvar value without trailing slashes into out; false if unusable
static qbool MVD_GetDirCvar(const cvar_t *var, char *out, size_t outsize)
{
	size_t l;
	dp_strlcpy(out, var->string, outsize);
	l = strlen(out);
	while (l > 0 && out[l - 1] == '/')
		out[--l] = 0;
	if (!l || FS_CheckNastyPath(out, false) || !strncasecmp(out, "dlcache", 7) || strlen(var->string) >= outsize || !MVD_DirComponentsOk(out))
		return false;
	return true;
}

// sv_mvdemo_dir without trailing slashes into out; false if unusable
static qbool MVD_GetDir(char *out, size_t outsize)
{
	return MVD_GetDirCvar(&sv_mvdemo_dir, out, outsize);
}

// sv_mvdemo_partdir without trailing slashes into out; false if unusable
static qbool MVD_GetPartDir(char *out, size_t outsize)
{
	return MVD_GetDirCvar(&sv_mvdemo_partdir, out, outsize);
}

// true if path (normalised: no "//", no trailing '/') is dir or lies inside it;
// case-insensitive (Windows, case-insensitive file systems)
static qbool MVD_PathInDir(const char *path, const char *dir)
{
	size_t l = strlen(dir);
	return !strncasecmp(path, dir, l) && (!path[l] || path[l] == '/');
}

// ^[A-Za-z0-9._-]+\.dem$ (case-insensitive extension)
static qbool MVD_IsDemoName(const char *name)
{
	size_t l = strlen(name);
	const char *p;
	if (l < 5 || strcasecmp(name + l - 4, ".dem"))
		return false;
	for (p = name;*p;p++)
		if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-'))
			return false;
	return true;
}

// <anything>.<8 hex digits>.part (the names MVD_Start gives recordings)
static qbool MVD_IsPartName(const char *name)
{
	size_t l = strlen(name);
	const char *p;
	if (l < 15 || strcasecmp(name + l - 5, ".part") || name[l - 14] != '.')
		return false;
	for (p = name + l - 13;p < name + l - 5;p++)
		if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')))
			return false;
	return true;
}

// true if the file (absolute path) starts like a multiview demo written by
// MVD_WriteHeader: "-1\n", then a record whose payload is "MVD1" + MVD_HDR
static qbool MVD_HasDemoHeader(const char *full)
{
	unsigned char buf[24];
	qfile_t *f = FS_SysOpen(full, "rb", false);
	fs_offset_t n;
	if (!f)
		return false;
	n = FS_Read(f, buf, sizeof(buf));
	FS_Close(f);
	return n == (fs_offset_t)sizeof(buf) && !memcmp(buf, "-1\n", 3) && !memcmp(buf + 19, MVD_MAGIC, 4) && buf[23] == MVD_HDR;
}

#define MVD_PRUNE_MAX 1000

// deletes the files of one directory (relative to the game directory) that
// are older than cutoff; parts (sv_mvdemo_partdir) = <name>.<hex>.part, else
// (sv_mvdemo_dir) ^[A-Za-z0-9._-]+\.dem$ and <name>.<hex>.part (crash
// leftovers of older builds, interrupted copies) that start with a
// multiview demo header (other demos in a shared folder are kept); only
// regular files (no directories, symbolic links, reparse points) of the
// real directory (never a pak), never the current recording
static int MVD_PruneDir(const char *dir, qbool parts, double cutoff, int budget)
{
	char base[MAX_OSPATH + MAX_QPATH], full[MAX_OSPATH + MAX_QPATH * 2];
	stringlist_t list;
	const char *name, *cur1 = NULL, *cur2 = NULL;
	double mtime;
	qbool isregular, ispart;
	int i, n = 0;

	if (mvd.active || mvd.start_pending || mvd.file)
	{
		cur1 = strrchr(mvd.path, '/');
		cur1 = cur1 ? cur1 + 1 : mvd.path;
		cur2 = strrchr(mvd.partpath, '/');
		cur2 = cur2 ? cur2 + 1 : mvd.partpath;
	}
	dpsnprintf(base, sizeof(base), "%s/%s/", fs_gamedir, dir);
	stringlistinit(&list);
	listdirectory(&list, base, "");
	for (i = 0;i < list.numstrings && n < budget;i++)
	{
		name = list.strings[i];
		if (strchr(name, '/') || strchr(name, '\\'))
			continue;
		ispart = MVD_IsPartName(name);
		if (!ispart && (parts || !MVD_IsDemoName(name)))
			continue;
		if ((cur1 && cur1[0] && !strcasecmp(name, cur1)) || (cur2 && cur2[0] && !strcasecmp(name, cur2)))
			continue;
		if (strlen(base) + strlen(name) >= MAX_OSPATH || dpsnprintf(full, sizeof(full), "%s%s", base, name) < 0)
			continue;
		// written so that a NaN cutoff deletes nothing
		if (!FS_SysFileInfo(full, &mtime, &isregular) || !isregular || !(mtime < cutoff))
			continue;
		if (!parts && !MVD_HasDemoHeader(full))
			continue;
		if (FS_SysRemove(full))
			n++;
	}
	stringlistfreecontents(&list);
	return n;
}

// sv_mvdemo_maxage: deletes old demos of sv_mvdemo_dir and old leftover
// .part files of sv_mvdemo_partdir (at most MVD_PRUNE_MAX per run)
static void MVD_Prune(void)
{
	char dir[MAX_QPATH], partdir[MAX_QPATH];
	double cutoff;
	int n = 0;

	if (!(sv_mvdemo_maxage.value > 0))   // also NaN
		return;
	cutoff = (double)time(NULL) - sv_mvdemo_maxage.value * 86400.0;
	if (MVD_GetDir(dir, sizeof(dir)))
		n += MVD_PruneDir(dir, false, cutoff, MVD_PRUNE_MAX);
	if (MVD_GetPartDir(partdir, sizeof(partdir)) && (!MVD_GetDir(dir, sizeof(dir)) || !MVD_PathInDir(partdir, dir)))
		n += MVD_PruneDir(partdir, true, cutoff, MVD_PRUNE_MAX - n);
	if (n)
		Con_Printf("mvdemo: deleted %i file(s) older than %g day(s)%s\n", n, sv_mvdemo_maxage.value, n >= MVD_PRUNE_MAX ? " (limit reached, more next time)" : "");
}

// <dir>/<date>_<map>_<matchid>.dem, unique, at most MVD_PATH_BUDGET bytes
static qbool MVD_BuildPath(const char *dir, const char *matchid, char *out, size_t outsize)
{
	char date[64], map[33], id[49], base[MAX_QPATH], full[MAX_OSPATH + MAX_QPATH];
	size_t fixed, maplen, idlen;
	int k;

	Sys_TimeString(date, sizeof(date), sv_mvdemo_nameformat.string);
	MVD_SanitizeName(date);
	dp_strlcpy(map, sv.worldbasename, sizeof(map));
	MVD_SanitizeName(map);
	dp_strlcpy(id, matchid, sizeof(id));
	MVD_SanitizeName(id);

	// "<dir>/<date>_<map>_<id>_NN.dem": shorten the id, then the map
	fixed = strlen(dir) + 1 + strlen(date) + 1 + 1 + 3 + 4;
	maplen = strlen(map);
	idlen = strlen(id);
	if (fixed + maplen + idlen > MVD_PATH_BUDGET)
	{
		size_t over = fixed + maplen + idlen - MVD_PATH_BUDGET;
		size_t cut = over < idlen ? over : idlen;
		idlen -= cut;
		over -= cut;
		cut = over < maplen ? over : maplen;
		maplen -= cut;
		over -= cut;
		if (over)
		{
			Con_Printf(CON_ERROR "mvdemo: sv_mvdemo_dir/sv_mvdemo_nameformat too long for a %i byte path\n", MVD_PATH_BUDGET);
			return false;
		}
		map[maplen] = 0;
		id[idlen] = 0;
	}
	dpsnprintf(base, sizeof(base), "%s/%s_%s_%s", dir, date, map, id);
	for (k = 1;k < 100;k++)
	{
		if (k == 1)
			dpsnprintf(out, outsize, "%s.dem", base);
		else
			dpsnprintf(out, outsize, "%s_%i.dem", base, k);
		dpsnprintf(full, sizeof(full), "%s/%s", fs_gamedir, out);
		if (!FS_SysFileExists(full))
			return true;
	}
	Con_Printf(CON_ERROR "mvdemo: no free file name for %s\n", base);
	return false;
}

/*
=============================================================================

Start / stop

=============================================================================
*/

static void MVD_InitPseudoClient(client_t *c, prvm_edict_t *ed, const char *name)
{
	prvm_prog_t *prog = SVVM_prog;
	int i;
	memset(c, 0, sizeof(*c));
	c->active = c->prespawned = c->spawned = c->begun = true;   // never in svs.clients, so never consulted by client loops
	c->mvdemo_pseudoclient = true;
	c->netconnection = NULL;
	c->edict = ed;
	c->clientcamera = PRVM_NUM_FOR_EDICT(ed);
	c->rate = 1000000000;
	dp_strlcpy(c->name, name, sizeof(c->name));
	c->unreliablemsg.data = c->unreliablemsg_data;
	c->unreliablemsg.maxsize = sizeof(c->unreliablemsg_data);
	c->entitydatabase5 = EntityFrame5_AllocDatabase(mvd_mempool);
	for (i = 0;i < prog->max_edicts;i++)
		c->csqcentitysendflags[i] = 0xFFFFFF;
	for (i = 0;i < NUM_CSQCENTITYDB_FRAMES;i++)
		c->csqcentityframehistory[i].framenum = -1;
}

static void MVD_FreePseudoClient(client_t **cp)
{
	client_t *c = *cp;
	if (!c)
		return;
	if (c->entitydatabase5)
		EntityFrame5_FreeDatabase(c->entitydatabase5);
	Mem_Free(c);
	*cp = NULL;
}

static qbool MVD_CanAllocEdict(prvm_prog_t *prog)
{
	int i;
	if (prog->num_edicts < prog->limit_edicts)
		return true;
	for (i = prog->reserved_edicts + 1;i < prog->num_edicts;i++)
		if (PRVM_ED_CanAlloc(prog, PRVM_EDICT_NUM(i)))
			return true;
	return false;
}

static void MVD_WriteHeader(const char *matchid, int flags)
{
	char date[32];
	time_t t = time(NULL);
	struct tm *tm = gmtime(&t);
	sizebuf_t *b;

	if (!tm || !strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", tm))
		dp_strlcpy(date, "1970-01-01T00:00:00Z", sizeof(date));

	if (!MVD_Reserve(3))
		return;
	MVD_Put("-1\n", 3);

	b = MVD_BeginBody(MVD_HDR);
	MSG_WriteByte(b, MVD_VERSION_MAJOR);
	MSG_WriteByte(b, MVD_VERSION_MINOR);
	MSG_WriteShort(b, flags);
	MSG_WriteByte(b, svs.maxclients);
	MSG_WriteByte(b, 0);
	MSG_WriteShort(b, mvd.R);
	MSG_WriteLong(b, Protocol_NumberForEnum(sv.protocol));
	MSG_WriteFloat(b, sys_ticrate.value * mvd.framedivisor);
	MSG_WriteFloat(b, mvd.keyframe_interval);
	MSG_WriteFloat(b, mvd.start_time);
	MSG_WriteShort(b, MAX_CL_STATS);
	MSG_WriteShort(b, 0);
	MSG_WriteString(b, matchid);
	MSG_WriteString(b, sv.worldbasename);
	MSG_WriteString(b, hostname.string);
	MSG_WriteString(b, engineversion);
	MSG_WriteString(b, date);
	MVD_EndBody(b);
}

static void MVD_WriteCsprogs(void)
{
	sizebuf_t sb;
	int k = 0;
	memset(&sb, 0, sizeof(sb));
	sb.data = mvd_part_buf;
	sb.maxsize = NET_MAXMESSAGE;
	while (MakeDownloadPacket(sv.csqc_progname, svs.csqc_progdata, sv.csqc_progsize, sv.csqc_progcrc, k++, &sb, sv.protocol))
		MVD_WriteBaseRecord(sb.data, sb.cursize);
}

// checks shared by SV_MVDemo_Start and the deferred start; false (with a message) on refusal
static qbool MVD_CanStart(char *dir, size_t dirsize, char *partdir, size_t partdirsize)
{
	prvm_prog_t *prog = SVVM_prog;
	if (!sv.active || sv.state != ss_active || !prog->loaded)
	{
		Con_Printf("mvdemo: no server running\n");
		return false;
	}
	if (mvd.in_frame)
	{
		Con_Printf("mvdemo: cannot start while a recorded frame is being built\n");
		return false;
	}
	if (sv.protocol != PROTOCOL_DARKPLACES5 && sv.protocol != PROTOCOL_DARKPLACES6 && sv.protocol != PROTOCOL_DARKPLACES7 && sv.protocol != PROTOCOL_DARKPLACES8)
	{
		Con_Printf("mvdemo: protocol %s is not supported (needs DP5..DP8)\n", Protocol_NameForEnum(sv.protocol));
		return false;
	}
	if (!MVD_GetDir(dir, dirsize))
	{
		Con_Printf(CON_ERROR "mvdemo: invalid sv_mvdemo_dir \"%s\"\n", sv_mvdemo_dir.string);
		return false;
	}
	if (!MVD_GetPartDir(partdir, partdirsize))
	{
		Con_Printf(CON_ERROR "mvdemo: invalid sv_mvdemo_partdir \"%s\"\n", sv_mvdemo_partdir.string);
		return false;
	}
	if (MVD_PathInDir(partdir, dir))
	{
		Con_Printf(CON_ERROR "mvdemo: sv_mvdemo_partdir \"%s\" must not be sv_mvdemo_dir \"%s\" or inside it (recordings in progress would be served), not recording\n", partdir, dir);
		return false;
	}
	if (!MVD_CanAllocEdict(prog))
	{
		Con_Printf(CON_ERROR "mvdemo: no free edict for the recorder entity\n");
		return false;
	}
	return true;
}

// validates and reserves the file name; the file is opened by MVD_StartNow at
// the top of the next SV_SendClientMessages, where no QC is executing (so the
// tees never switch on in the middle of a QC message) and where tick 0 is
// written in the same call (so HDR start_time is the time of tick 0)
qbool SV_MVDemo_Start(const char *matchid)
{
	char dir[MAX_QPATH], partdir[MAX_QPATH], path[MAX_QPATH], id[64];

	if (mvd.active)
	{
		Con_Printf("mvdemo: already recording to %s\n", mvd.path);
		return false;
	}
	if (mvd.start_pending)
	{
		Con_Printf("mvdemo: a start is already pending (%s)\n", mvd.path);
		return false;
	}
	if (!MVD_CanStart(dir, sizeof(dir), partdir, sizeof(partdir)))
		return false;

	if (matchid && matchid[0])
		dp_strlcpy(id, matchid, sizeof(id));
	else if (mvd.pending_matchid[0])
		dp_strlcpy(id, mvd.pending_matchid, sizeof(id));
	else
		dpsnprintf(id, sizeof(id), "%08x", (unsigned int)(Sys_DirtyTime() * 1000003.0) ^ (unsigned int)time(NULL));

	if (!MVD_BuildPath(dir, id, path, sizeof(path)))
		return false;

	dp_strlcpy(mvd.path, path, sizeof(mvd.path));
	dp_strlcpy(mvd.matchid, id, sizeof(mvd.matchid));
	mvd.start_pending = true;
	mvd.autostart_armed = false;
	mvd_wants_start = true;
	return true;
}

// QC MVDemo_RecorderJoin, if the progs define it with a body (a prototype
// without a body, or a builtin of that name, does not count: it would turn
// omniscient mode on for progs that do not handle the recorder)
static func_t MVD_FindJoinFunction(prvm_prog_t *prog)
{
	func_t f = PRVM_ED_FindFunctionOffset(prog, "MVDemo_RecorderJoin");
	if (f <= 0 || f >= (func_t)prog->numfunctions || prog->functions[f].first_statement <= 0)
		return 0;
	return f;
}

// the actual start (only from SV_MVDemo_FrameBegin)
static qbool MVD_StartNow(void)
{
	prvm_prog_t *prog = SVVM_prog;
	char dir[MAX_QPATH], partdir[MAX_QPATH], full[MAX_OSPATH + MAX_QPATH];
	const char *name;
	qbool omniscient;
	int flags;
	mvd_partwriter_t w;
	prvm_edict_t *ed;

	mvd.start_pending = false;
	if (!MVD_CanStart(dir, sizeof(dir), partdir, sizeof(partdir)))
		return false;
	// the reserved name may have been taken meanwhile (another server process)
	dpsnprintf(full, sizeof(full), "%s/%s", fs_gamedir, mvd.path);
	if (FS_SysFileExists(full) && !MVD_BuildPath(dir, mvd.matchid, mvd.path, sizeof(mvd.path)))
		return false;

	// written under a temporary name in sv_mvdemo_partdir and moved at the
	// stop: other readers of sv_mvdemo_dir (another server process on the
	// same userdir, an HTTP server for sv_mvdemo_url) never see a live
	// recording (no rand(): QC random() shares the C RNG sequence)
	name = strrchr(mvd.path, '/');
	name = name ? name + 1 : mvd.path;
	dpsnprintf(mvd.partpath, sizeof(mvd.partpath), "%s/%s.%08x.part", partdir, name,
		(unsigned int)(unsigned long long)(Sys_DirtyTime() * 1000000007.0) ^ ((unsigned int)time(NULL) * 2654435761u) ^ (unsigned int)(size_t)&mvd);
	mvd.file = FS_OpenRealFile(mvd.partpath, "wb", false);
	if (!mvd.file)
	{
		Con_Printf(CON_ERROR "mvdemo: could not open %s for writing\n", mvd.partpath);
		return false;
	}
	dp_strlcpy(mvd.partdir, partdir, sizeof(mvd.partdir));
	MVD_Prune();

	if (sv_mvdemo_omniscient.integer < 0)
		omniscient = MVD_FindJoinFunction(prog) != 0 && prog->globaloffsets.sv_mvdemo_recorder >= 0;
	else
		omniscient = sv_mvdemo_omniscient.integer != 0;

	dp_strlcpy(mvd.dir, dir, sizeof(mvd.dir));
	mvd.omniscient = omniscient;
	mvd.framedivisor = bound(1, sv_mvdemo_framedivisor.integer, 8);
	mvd.keyframe_interval = bound(1, sv_mvdemo_keyframe_interval.value, 60);
	mvd.wbuf = (unsigned char *)Mem_Alloc(mvd_mempool, MVD_WRITEBUF_SIZE);
	mvd.wbufsize = MVD_WRITEBUF_SIZE;
	mvd.wfill = mvd.wsafe = 0;
	mvd.flushed = 0;
	mvd.lastflush = host.realtime;
	mvd.starttime_real = host.realtime;
	mvd.start_time = mvd.lasttime = (float)sv.time;
	mvd.tick = 0;
	mvd.framecounter = 0;
	mvd.recweaponmodel[0] = 0;
	mvd.recweaponmodelindex = 0;

	// the recorder entity R: never a client slot, never networked
	ed = PRVM_ED_Alloc(prog);
	PRVM_serveredictstring(ed, classname) = PRVM_SetEngineString(prog, "mvdemo_recorder");
	mvd.R = PRVM_NUM_FOR_EDICT(ed);
	mvd.rec = (client_t *)Mem_Alloc(mvd_mempool, sizeof(client_t));
	MVD_InitPseudoClient(mvd.rec, ed, "mvdemo");
	mvd.key = (client_t *)Mem_Alloc(mvd_mempool, sizeof(client_t));   // initialised per keyframe
	mvd.key_id = 0;
	mvd.keylastflag = -1;
	mvd.owner = (unsigned short *)Mem_Alloc(mvd_mempool, MVD_OWNER_KINDS * MAX_EDICTS * sizeof(*mvd.owner));
	mvd.ownerchanged = (unsigned char *)Mem_Alloc(mvd_mempool, MAX_EDICTS);
	mvd.ownerend = 0;
	MVD_ChunkInit(&mvd.rel, MVD_REL_MAX, "reliable stream");
	MVD_ChunkInit(&mvd.unrel, MVD_UNREL_MAX, "unreliable stream");
	mvd.keyrel.data = (unsigned char *)Mem_Alloc(mvd_mempool, MVD_PRIV_MAX);
	mvd.keyrel.maxsize = MVD_PRIV_MAX;
	mvd.keyrel.allowoverflow = true;
	mvd.privscratch.data = (unsigned char *)Mem_Alloc(mvd_mempool, MVD_PRIV_MAX);
	mvd.privscratch.maxsize = MVD_PRIV_MAX;
	mvd.privscratch.allowoverflow = true;
	mvd.maxclients = svs.maxclients;
	mvd.slots = (mvd_slot_t *)Mem_Alloc(mvd_mempool, mvd.maxclients * sizeof(mvd_slot_t));
	mvd.joinfunc = MVD_FindJoinFunction(prog);
	mvd.active = true;

	flags = (sv.csqc_progname[0] ? MVD_HDR_CSPROGS_EMBEDDED : 0) | (omniscient ? MVD_HDR_OMNISCIENT : 0);
	MVD_WriteHeader(mvd.matchid, flags);
	if (sv.csqc_progname[0])
		MVD_WriteCsprogs();
	MVD_PartBegin(&w);
	if (!MVD_WriteJoinState(&w))
	{
		if (!mvd.write_failed)
			Con_Printf(CON_ERROR "mvdemo: join state does not fit into a demo record\n");
		MVD_StopNow(true);
		return false;
	}

	mvd.first_tick = true;
	mvd.joinpending = true;          // QC join hook runs at tick 0, its bytes go out in tick 0's REL
	mvd.nextkeytime = sv.time;       // full tick (and keyframe) at tick 0

	// from now on the hooks run
	sv_mvdemo_client = mvd.rec;
	sv_mvdemo_recorder_entnum = mvd.R;
	sv_mvdemo_omniscient_effective = omniscient;
	if (MVD_HAVE_GLOBAL(sv_mvdemo_recorder))
		PRVM_serverglobaledict(sv_mvdemo_recorder) = mvd.R;

	Con_Printf("mvdemo: recording to %s (R = %i%s)\n", mvd.path, mvd.R, omniscient ? ", omniscient" : "");
	return true;
}

static void MVD_WriteTrailer(void)
{
	sizebuf_t *b;
	unsigned char disc = svc_disconnect;
	unsigned long long idx_offset = 0;
	int first, count, i;

	MVD_WriteBaseRecord(&disc, 1);

	if (mvd.numkeys > 0)
	{
		idx_offset = MVD_Offset();
		for (first = 0;first < mvd.numkeys;first += count)
		{
			count = min(MVD_IDX_PER_RECORD, mvd.numkeys - first);
			b = MVD_BeginBody(MVD_IDX);
			MSG_WriteLong(b, first);
			MSG_WriteLong(b, count);
			MSG_WriteByte(b, first + count >= mvd.numkeys ? 1 : 0);
			for (i = first;i < first + count;i++)
			{
				MSG_WriteLong(b, (int)mvd.keys[i].tick);
				MSG_WriteFloat(b, mvd.keys[i].time);
				MVD_WriteU64(b, mvd.keys[i].offset);
			}
			MVD_EndBody(b);
		}
	}

	b = MVD_BeginBody(MVD_FOOTER);
	MSG_WriteByte(b, MVD_VERSION_MAJOR);
	MSG_WriteShort(b, 0);
	MVD_WriteU64(b, idx_offset);
	MSG_WriteLong(b, mvd.numkeys);
	MSG_WriteFloat(b, mvd.start_time);
	MSG_WriteFloat(b, mvd.lasttime);
	SZ_Write(b, (const unsigned char *)MVD_FOOTER_MAGIC, 4);
	MVD_EndBody(b);
}

// copies from into to (absolute paths, to is created or truncated) and
// checks the size; false on failure (to is removed)
static qbool MVD_CopyFile(const char *from, const char *to)
{
	static unsigned char buf[65536];
	qfile_t *in, *out;
	fs_offset_t n, total = 0, size;
	qbool ok = true;

	in = FS_SysOpen(from, "rb", false);
	if (!in)
		return false;
	out = FS_SysOpen(to, "wb", false);
	if (!out)
	{
		FS_Close(in);
		return false;
	}
	size = FS_FileSize(in);
	while ((n = FS_Read(in, buf, sizeof(buf))) > 0)
	{
		if (FS_Write(out, buf, (size_t)n) != n)
		{
			ok = false;
			break;
		}
		total += n;
	}
	FS_Close(in);
	if (FS_Close(out) != 0 || total != size)
		ok = false;
	if (!ok)
		FS_SysRemove(to);
	return ok;
}

// gives the closed file its final name (mvd.path, or <name>_rN.dem if another
// server process took that name meanwhile); false = it keeps mvd.partpath
// (then mvd_lastpath names the .part file, never the .dem: QC that
// announces a download should use mvdemo_command("lastfile") once the
// recording is closed, the path returned by "stop" may not exist)
static qbool MVD_FinishFile(void)
{
	char from[MAX_OSPATH + MAX_QPATH * 2 + 32], to[MAX_OSPATH + MAX_QPATH], tmp[MAX_OSPATH + MAX_QPATH + 32], base[MAX_QPATH];
	const char *suffix;
	size_t l;
	int k, err = 0;

	if (!mvd.partpath[0])
		return false;
	dpsnprintf(from, sizeof(from), "%s/%s", fs_gamedir, mvd.partpath);
	dp_strlcpy(base, mvd.path, sizeof(base));
	l = strlen(base);
	if (l > 4 && !strcasecmp(base + l - 4, ".dem"))
		base[l - 4] = 0;
	for (k = 1;k < 100;k++)
	{
		if (k > 1)
			dpsnprintf(mvd.path, sizeof(mvd.path), "%s_r%i.dem", base, k);
		dpsnprintf(to, sizeof(to), "%s/%s", fs_gamedir, mvd.path);
		if (k == 1)
			FS_CreatePath(to);   // the final folder may not exist yet (only partdir was created)
		if (FS_SysFileExists(to))
			continue;
		errno = 0;
		if (FS_SysRename(from, to))
			return true;
		err = errno;
		if (err != EXDEV)
			break;
		// sv_mvdemo_partdir and sv_mvdemo_dir are on different file systems
		// (e.g. sv_mvdemo_dir links to a web root on another disk): copy to
		// <final name>.<hex>.part next to the final name (not a .dem, so not
		// listed; a leftover is pruned like the crash leftovers), then
		// rename that on the same file system
		l = strlen(mvd.partpath);
		suffix = l >= 14 ? mvd.partpath + l - 14 : ".part";   // ".<hex>.part"
		dpsnprintf(tmp, sizeof(tmp), "%s%s", to, suffix);
		Con_Printf("mvdemo: %s and %s are on different file systems, copying the demo\n", sv_mvdemo_partdir.string, sv_mvdemo_dir.string);
		if (!MVD_CopyFile(from, tmp))
		{
			Con_Printf(CON_ERROR "mvdemo: could not copy %s to %s\n", mvd.partpath, tmp);
			err = 0;
			break;
		}
		errno = 0;
		if (FS_SysFileExists(to) ? (errno = EEXIST) : !FS_SysRename(tmp, to))
		{
			err = errno;
			FS_SysRemove(tmp);
			break;
		}
		if (!FS_SysRemove(from))
			Con_Printf(CON_WARN "mvdemo: could not remove %s after copying it\n", mvd.partpath);
		return true;
	}
	Con_Printf(CON_ERROR "mvdemo: could not rename %s to %s.dem (%s), the demo stays under the temporary name\n", mvd.partpath, base, err ? strerror(err) : "name taken or copy failed");
	return false;
}

// immediate stop; allowqc = R may be ED_Free'd (QC state is consistent)
static void MVD_StopNow(qbool allowqc)
{
	prvm_prog_t *prog = SVVM_prog;
	unsigned int ticks, numkeys;
	double avg, cpumax, keycpumax;
	qbool failed, unnamed = false;
	int R;

	if (!mvd.active)
		return;

	// 1-3: trailer (skipped after a write error: it would fail again)
	if (!mvd.write_failed)
	{
		MVD_WriteTrailer();
		MVD_Flush();
	}
	failed = mvd.write_failed;
	// 4: close
	if (mvd.file)
		FS_Close(mvd.file);
	mvd.file = NULL;
	if (MVD_FinishFile())
	{
		dp_strlcpy(mvd_lastpath, mvd.path, sizeof(mvd_lastpath));
		mvd_lastsize = failed ? 0 : mvd.flushed;
	}
	else
	{
		// left under the temporary name: "lastfile" gives the .part path,
		// which MVDemo_SafePath in QC refuses to announce (QC must use
		// "lastfile", not the path "stop" returned)
		dp_strlcpy(mvd_lastpath, mvd.partpath, sizeof(mvd_lastpath));
		mvd_lastsize = 0;
		unnamed = true;
	}

	// 5: hooks off, QC sees the global go back to world only after the file is complete
	sv_mvdemo_client = NULL;
	sv_mvdemo_recorder_entnum = 0;
	sv_mvdemo_omniscient_effective = false;
	if (MVD_HAVE_GLOBAL(sv_mvdemo_recorder))
		PRVM_serverglobaledict(sv_mvdemo_recorder) = 0;
	if (MVD_HAVE_GLOBAL(sv_mvdemo_keyframe))
		PRVM_serverglobalfloat(sv_mvdemo_keyframe) = 0;

	if (sv.writeentitiestoclient_client == mvd.rec || (mvd.key && sv.writeentitiestoclient_client == mvd.key))
	{
		sv.writeentitiestoclient_client = NULL;
		sv.writeentitiestoclient_recorder = false;
	}
	if (host_client == mvd.rec || (mvd.key && host_client == mvd.key))
		host_client = svs.clients;
	MVD_FreePseudoClient(&mvd.rec);
	MVD_FreePseudoClient(&mvd.key);
	if (mvd.keybuf)
		Mem_Free(mvd.keybuf);
	if (mvd.owner)
		Mem_Free(mvd.owner);
	if (mvd.ownerchanged)
		Mem_Free(mvd.ownerchanged);
	MVD_ChunkFree(&mvd.rel);
	MVD_ChunkFree(&mvd.unrel);
	if (mvd.keyrel.data)
		Mem_Free(mvd.keyrel.data);
	if (mvd.privscratch.data)
		Mem_Free(mvd.privscratch.data);
	if (mvd.slots)
	{
		int i;
		for (i = 0;i < mvd.maxclients;i++)
			MVD_SlotFreeBuffers(mvd.slots + i);
		Mem_Free(mvd.slots);
	}
	if (mvd.wbuf)
		Mem_Free(mvd.wbuf);
	if (mvd.keys)
		Mem_Free(mvd.keys);

	R = mvd.R;
	if (allowqc && sv.active && prog->loaded && R > svs.maxclients && R < prog->num_edicts && !PRVM_EDICT_NUM(R)->free)
		PRVM_ED_Free(prog, PRVM_EDICT_NUM(R));

	ticks = mvd.tick;
	numkeys = mvd.numkeys;
	avg = mvd.cpu_frames ? mvd.cpu_acc / mvd.cpu_frames : 0;
	cpumax = mvd.cpu_max;
	keycpumax = mvd.key_cpu_max;

	// 6
	if (failed)
		Con_Printf(CON_ERROR "mvdemo: write failed, %s left unterminated\n", mvd_lastpath);
	else if (!unnamed)
		Con_Printf("mvdemo: stopped %s, %llu bytes, %u ticks, %u keyframes, avg %.0f us/tick, max %.0f us, key max %.0f us\n",
			mvd_lastpath, mvd_lastsize, ticks, numkeys, avg * 1000000.0, cpumax * 1000000.0, keycpumax * 1000000.0);

	{
		// keep what must survive the stop
		char pending[sizeof(mvd.pending_matchid)];
		dp_strlcpy(pending, mvd.pending_matchid, sizeof(pending));
		memset(&mvd, 0, sizeof(mvd));
		dp_strlcpy(mvd.pending_matchid, pending, sizeof(mvd.pending_matchid));
	}
	mvd_wants_start = false;
}

void SV_MVDemo_RequestStop(void)
{
	if (!mvd.active)
		return;
	if (!sv.active)
	{
		MVD_StopNow(false);
		return;
	}
	mvd.stop_requested = true;
	mvd.stop_at = 0;
}

/*
=============================================================================

Lifecycle hooks

=============================================================================
*/

void SV_MVDemo_SpawnServerBegin(void)
{
	// no QC may run here (the VM is about to shut down) and R dies with it
	MVD_StopNow(false);
	mvd.pending_matchid[0] = 0;
	mvd.start_pending = false;
	mvd.autostart_armed = false;
	mvd_wants_start = false;
}

void SV_MVDemo_SpawnServerEnd(void)
{
	if (!sv_mvdemo.integer || mvd.active || mvd.start_pending)
		return;
	if (sv_mvdemo_minplayers.integer <= 0)
		SV_MVDemo_Start(NULL);
	else
	{
		mvd.autostart_armed = true;
		mvd_wants_start = true;
	}
}

void SV_MVDemo_Shutdown(void)
{
	prvm_prog_t *prog = SVVM_prog;
	// may run after a Host_Error longjmp out of SV_MVDemo_Frame: trust no
	// per-frame state, wbuf only holds complete records
	if ((mvd.rec && host_client == mvd.rec) || (mvd.key && host_client == mvd.key))
		host_client = svs.clients;
	sv.writeentitiestoclient_client = NULL;
	sv.writeentitiestoclient_recorder = false;
	MVD_StopNow(false);
	if (MVD_HAVE_GLOBAL(sv_mvdemo_recorder))
		PRVM_serverglobaledict(sv_mvdemo_recorder) = 0;
	if (MVD_HAVE_GLOBAL(sv_mvdemo_keyframe))
		PRVM_serverglobalfloat(sv_mvdemo_keyframe) = 0;
	memset(&mvd, 0, sizeof(mvd));
	mvd_wants_start = false;
}

void SV_MVDemo_FrameBegin(void)
{
	int i, humans;
	mvd_wants_start = false;
	if (mvd.active)
	{
		mvd.start_pending = mvd.autostart_armed = false;
		return;
	}
	if (mvd.start_pending)
	{
		if (!MVD_StartNow())
			Con_Printf(CON_WARN "mvdemo: start of %s failed\n", mvd.path);
		return;
	}
	if (mvd.autostart_armed)
	{
		if (!sv_mvdemo.integer)
		{
			// switched off before enough players came
			mvd.autostart_armed = false;
			return;
		}
		for (i = 0, humans = 0;i < svs.maxclients;i++)
			if (svs.clients[i].active && svs.clients[i].netconnection && svs.clients[i].begun)
				humans++;
		if (humans < sv_mvdemo_minplayers.integer)
		{
			mvd_wants_start = true;   // keep checking
			return;
		}
		mvd.autostart_armed = false;
		if (!SV_MVDemo_Start(NULL) || !MVD_StartNow())
			Con_Printf(CON_WARN "mvdemo: auto-start failed, not retrying on this map\n");
	}
}

/*
=============================================================================

Per frame

=============================================================================
*/

// globals that building a recorder frame changes (01-engine-recorder.md section 17)
typedef struct mvd_savedglobals_s
{
	client_t *host_client;
	sizebuf_t *msg;
	int clientnumber, cliententitynumber;
	struct client_s *client;
	qbool recorder;
}
mvd_savedglobals_t;

static void MVD_SaveGlobals(mvd_savedglobals_t *g)
{
	g->host_client = host_client;
	g->msg = sv.writeentitiestoclient_msg;
	g->clientnumber = sv.writeentitiestoclient_clientnumber;
	g->cliententitynumber = sv.writeentitiestoclient_cliententitynumber;
	g->client = sv.writeentitiestoclient_client;
	g->recorder = sv.writeentitiestoclient_recorder;
}

static void MVD_RestoreGlobals(const mvd_savedglobals_t *g)
{
	host_client = g->host_client;
	sv.writeentitiestoclient_msg = g->msg;
	sv.writeentitiestoclient_clientnumber = g->clientnumber;
	sv.writeentitiestoclient_cliententitynumber = g->cliententitynumber;
	sv.writeentitiestoclient_client = g->client;
	sv.writeentitiestoclient_recorder = g->recorder;
}

// QC MVDemo_RecorderJoin(R, iskeyframe), if the progs define it
static void MVD_CallJoin(int iskeyframe)
{
	prvm_prog_t *prog = SVVM_prog;
	prvm_edict_t *R;
	int oldself, oldother;
	if (!mvd.joinfunc || mvd.R >= prog->num_edicts)
		return;
	R = PRVM_EDICT_NUM(mvd.R);
	if (R->free)
		return;
	oldself = PRVM_serverglobaledict(self);
	oldother = PRVM_serverglobaledict(other);
	PRVM_serverglobalfloat(time) = sv.time;
	PRVM_serverglobaledict(self) = PRVM_EDICT_TO_PROG(R);
	PRVM_serverglobaledict(other) = PRVM_EDICT_TO_PROG(prog->edicts);
	PRVM_G_INT(OFS_PARM0) = PRVM_EDICT_TO_PROG(R);
	PRVM_G_FLOAT(OFS_PARM1) = iskeyframe;
	prog->ExecuteProgram(prog, mvd.joinfunc, "QC function MVDemo_RecorderJoin is missing");
	PRVM_serverglobaledict(self) = oldself;
	PRVM_serverglobaledict(other) = oldother;
}

// a DGRAM built in mvd_dgram_buf still starts with its svc_time (prefix,
// or the time of this tick) and fits into a record; false if an entity
// update overflowed the whole buffer (SZ_GetSpace cleared it)
static qbool MVD_DgramIntact(const sizebuf_t *msg, const unsigned char *prefix)
{
	sizebuf_t t;
	unsigned char buf[5];
	if (msg->cursize < 5 || msg->cursize > MVD_MAX_SVC)
		return false;
	if (!prefix)
	{
		memset(&t, 0, sizeof(t));
		t.data = buf;
		t.maxsize = sizeof(buf);
		MSG_WriteByte(&t, svc_time);
		MSG_WriteFloat(&t, sv.time);
		prefix = buf;
	}
	return !memcmp(msg->data, prefix, 5);
}

// something is still unsent for a keyframe pseudo client
static qbool MVD_PseudoClientPending(const client_t *c)
{
	const entityframe5_database_t *d = c->entitydatabase5;
	int n;
	for (n = 0;n < c->csqcnumedicts;n++)
		if ((c->csqcentityscope[n] & SCOPE_WANTSEND) && c->csqcentitysendflags[n])
			return true;
	if (d)
		for (n = 0;n < d->maxedicts;n++)
			if (d->deltabits[n])
				return true;
	return false;
}

// bytes QC addressed to R during the keyframe, as a part of their own
static void MVD_KeyFlushRel(void)
{
	if (mvd.keyrel.overflowed)
		Con_Printf(CON_WARN "mvdemo: keyframe %u: messages to the recorder exceeded %i bytes, dropped\n", mvd.key_id, mvd.keyrel.maxsize);
	else if (mvd.keyrel.cursize > 0)
		MVD_KeyPart(mvd.keyrel.data, mvd.keyrel.cursize);
	SZ_Clear(&mvd.keyrel);
	mvd.keyrel.overflowed = false;
}

// section 10 step 9: the shadow keyframe (01-engine-recorder.md 11.2);
// recstats = R's stats of this tick
static void MVD_WriteKeyframe(const int *recstats)
{
	prvm_prog_t *prog = SVVM_prog;
	double t0 = Sys_DirtyTime(), dt;
	client_t *k = mvd.key;
	prvm_edict_t *R = PRVM_EDICT_NUM(mvd.R);
	mvd_partwriter_t w;
	sizebuf_t msg;
	unsigned long long off0;
	qbool ok;
	int n;
	unsigned char prefix[5];

	MVD_InitPseudoClient(k, R, "mvdemo_key");
	// frame numbers stay monotonic in the base stream's numbering
	k->entitydatabase5->latestframenum = mvd.rec->entitydatabase5->latestframenum;
	mvd.keyfill = 0;
	mvd.keyparts = 0;
	mvd.keylastflag = -1;
	mvd.inkey = true;
	SZ_Clear(&mvd.keyrel);
	mvd.keyrel.overflowed = false;
	if (MVD_HAVE_GLOBAL(sv_mvdemo_keyframe))
		PRVM_serverglobalfloat(sv_mvdemo_keyframe) = 1;

	// join state (00-format.md 6.2 items 1-7), then the QC join hook (item 8)
	MVD_PartBegin(&w);
	w.key = true;
	ok = MVD_WriteJoinState(&w);
	if (!ok)
		Con_Printf(CON_WARN "mvdemo: keyframe %u: join state does not fit into a demo record, keyframe skipped\n", mvd.key_id);
	if (ok)
	{
		host_client = mvd.rec;
		MVD_CallJoin(1);
		MVD_KeyFlushRel();
		ok = mvd.R < prog->num_edicts && !R->free;
	}

	// item 9: entity batches until everything was sent once
	if (ok)
	{
		host_client = k;
		for (n = 0;n < MVD_KEY_MAX_ENTITY_PARTS;n++)
		{
			memset(&msg, 0, sizeof(msg));
			msg.data = mvd_dgram_buf;
			msg.maxsize = sizeof(mvd_dgram_buf);
			MSG_WriteByte(&msg, svc_time);
			MSG_WriteFloat(&msg, sv.time);
			memcpy(prefix, msg.data, 5);
			Protocol_UpdateClientStats(recstats);   // host_client == k: every non-zero stat once
			SV_WriteEntitiesToClient(k, R, &msg, MVD_MAX_SVC);
			EntityFrame5_AckFrame(k->entitydatabase5, k->entitydatabase5->latestframenum);
			if (!MVD_DgramIntact(&msg, prefix))
			{
				Con_Printf(CON_WARN "mvdemo: keyframe %u: entity batch overflowed the message buffer, keyframe skipped\n", mvd.key_id);
				ok = false;
				break;
			}
			MVD_KeyFlushRel();                      // reliable before unreliable
			MVD_KeyPart(msg.data, msg.cursize);
			if (R->free || !MVD_PseudoClientPending(k))
				break;
		}
		if (ok && n == MVD_KEY_MAX_ENTITY_PARTS)
			Con_Printf(CON_WARN "mvdemo: keyframe %u incomplete (more than %i entity batches)\n", mvd.key_id, MVD_KEY_MAX_ENTITY_PARTS);
		host_client = mvd.rec;
		ok = ok && !R->free;
	}

	mvd.inkey = false;
	if (MVD_HAVE_GLOBAL(sv_mvdemo_keyframe))
		PRVM_serverglobalfloat(sv_mvdemo_keyframe) = 0;
	if (k->entitydatabase5)
		EntityFrame5_FreeDatabase(k->entitydatabase5);
	k->entitydatabase5 = NULL;
	if (sv.writeentitiestoclient_client == k)
		sv.writeentitiestoclient_client = NULL;

	// commit
	if (ok && mvd.keyparts > 0 && mvd.keylastflag >= 0)
	{
		mvd.keybuf[mvd.keylastflag] |= 1;           // LAST
		off0 = MVD_Offset();
		MVD_WriteBlock(mvd.keybuf, mvd.keyfill);
		if (!mvd.write_failed)
		{
			if (mvd.numkeys == mvd.maxkeys)
			{
				mvd.maxkeys = mvd.maxkeys ? mvd.maxkeys * 2 : 64;
				mvd.keys = (mvd_keyentry_t *)(mvd.keys ? Mem_Realloc(mvd_mempool, mvd.keys, mvd.maxkeys * sizeof(*mvd.keys)) : Mem_Alloc(mvd_mempool, mvd.maxkeys * sizeof(*mvd.keys)));
			}
			mvd.keys[mvd.numkeys].tick = mvd.tick;
			mvd.keys[mvd.numkeys].time = (float)sv.time;
			mvd.keys[mvd.numkeys].offset = off0;
			mvd.numkeys++;
			mvd.key_id++;
			mvd.key_bytes_last = mvd.keyfill;
			mvd.key_parts_last = mvd.keyparts;
			if (mvd.key_bytes_max < mvd.keyfill)
				mvd.key_bytes_max = mvd.keyfill;
		}
	}
	mvd.keyfill = 0;
	mvd.keyparts = 0;
	mvd.keylastflag = -1;
	// the buffer of an unusually large keyframe is not kept
	if (mvd.keymax > 4 * 1024 * 1024)
	{
		Mem_Free(mvd.keybuf);
		mvd.keybuf = NULL;
		mvd.keymax = 0;
	}

	dt = Sys_DirtyTime() - t0;
	mvd.key_cpu_last = dt;
	if (mvd.key_cpu_max < dt)
		mvd.key_cpu_max = dt;
}

static void MVD_Frame(void)
{
	prvm_prog_t *prog = SVVM_prog;
	double t0 = Sys_DirtyTime();
	mvd_savedglobals_t saved;
	qbool forcetick, keydue, tickfull, wrote = false, rgone = false;
	int unrelconsumed;
	sizebuf_t msg;
	int stats[MAX_CL_STATS];
	prvm_edict_t *R;

	if (!mvd.active || mvd.in_frame)
		return;
	MVD_SaveGlobals(&saved);
	mvd.in_frame = true;

	if (mvd.R >= prog->num_edicts || PRVM_EDICT_NUM(mvd.R)->free)
	{
		Con_Printf(CON_ERROR "mvdemo: recorder entity %i was removed, stopping\n", mvd.R);
		MVD_RestoreGlobals(&saved);
		mvd.in_frame = false;
		MVD_StopNow(false);
		return;
	}
	R = PRVM_EDICT_NUM(mvd.R);
	mvd.rec->edict = R;
	// 0. what the client loop left in dmg_take/dmg_save (also on frames without a tick)
	MVD_ResyncDamageSeen();

	// 2. a due stop forces the final tick, so the frame's last QC messages
	// (e.g. the MatchEnd scoreboard) are never lost to the divisor or a pause
	forcetick = mvd.stop_requested && (!mvd.stop_at || sv.time >= mvd.stop_at);
	if (!forcetick && !mvd.first_tick && (++mvd.framecounter % (unsigned int)mvd.framedivisor))
		goto out;
	if (!forcetick && !mvd.first_tick && (float)sv.time == mvd.lasttime)
		goto out;   // paused

	// 3. full side records on tick 0 and on keyframe ticks
	keydue = mvd.key_requested || sv.time >= mvd.nextkeytime;
	tickfull = mvd.first_tick || keydue;

	// 4. QC join hook (tick 0): what it sends to R lands in this tick's REL
	host_client = mvd.rec;
	if (mvd.joinpending)
	{
		mvd.joinpending = false;
		MVD_CallJoin(0);
		if (mvd.R >= prog->num_edicts || PRVM_EDICT_NUM(mvd.R)->free)
		{
			Con_Printf(CON_ERROR "mvdemo: recorder entity %i was removed by MVDemo_RecorderJoin, stopping\n", mvd.R);
			MVD_RestoreGlobals(&saved);
			mvd.in_frame = false;
			MVD_StopNow(false);
			return;
		}
	}

	// 5. DGRAM: svc_time, svc_clientdata(R), as many whole broadcast
	// chunks as fit into half a message, then everything an omniscient
	// observer receives (stats, CSQC and E5 entities)
	memset(&msg, 0, sizeof(msg));
	msg.data = mvd_dgram_buf;
	msg.maxsize = sizeof(mvd_dgram_buf);
	MSG_WriteByte(&msg, svc_time);
	MSG_WriteFloat(&msg, sv.time);
	MVD_WriteRecorderClientdata(&msg, stats);
	Protocol_UpdateClientStats(stats);   // host_client == mvd.rec
	unrelconsumed = MVD_UnrelIntoDgram(&msg);
	SV_WriteEntitiesToClient(mvd.rec, R, &msg, MVD_MAX_SVC);
	if (!MVD_DgramIntact(&msg, NULL))
	{
		// never write a record that does not start with whole messages:
		// this tick keeps only its time (the lost updates are not resent)
		Con_Printf(CON_WARN "mvdemo: tick %u: entity update overflowed the message buffer, tick written without entities\n", mvd.tick);
		msg.cursize = 0;
		msg.overflowed = false;
		MSG_WriteByte(&msg, svc_time);
		MSG_WriteFloat(&msg, sv.time);
	}
	// nobody acks the recorder: every frame counts as received
	EntityFrame5_AckFrame(mvd.rec->entitydatabase5, mvd.rec->entitydatabase5->latestframenum);

	// 6. REL (written after building the DGRAM, so bytes QC sent to R from a
	// SendEntity precede the entities that need them), 7. DGRAM, 8. the
	// broadcast chunks that did not fit
	// 5b. OWNERS diff, before a keyframe pass bumps sv.sententitiesmark
	MVD_ComputeOwners();

	MVD_ChunkWriteRecords(&mvd.rel, 0);
	MVD_WriteBaseRecord(msg.data, msg.cursize);
	// the footer's end_time is the last DGRAM's time, also when a Host_Error
	// longjmps out of the keyframe below
	mvd.lasttime = (float)sv.time;
	MVD_ChunkWriteRecords(&mvd.unrel, unrelconsumed);

	// 9. keyframe
	if (keydue)
	{
		MVD_WriteKeyframe(stats);
		mvd.key_requested = false;
		mvd.nextkeytime = sv.time + mvd.keyframe_interval;
		if (mvd.R >= prog->num_edicts || PRVM_EDICT_NUM(mvd.R)->free)
		{
			// QC removed R from a SendEntity/customize/join call: finish
			// this tick group, then stop without touching R
			Con_Printf(CON_ERROR "mvdemo: recorder entity %i was removed during a keyframe, stopping\n", mvd.R);
			rgone = true;
		}
	}

	// 10. OWNERS, ROSTER, POV; 11. PRIV
	MVD_WriteOwners(tickfull);
	MVD_WriteRoster(tickfull);
	MVD_WritePOV(tickfull);
	MVD_WritePriv();

	mvd.tick++;
	mvd.lasttime = (float)sv.time;
	mvd.first_tick = false;
	wrote = true;

	MVD_MaybeFlush();
	if (sv_mvdemo_maxsize.value > 0 && !mvd.stop_requested && MVD_Offset() >= (unsigned long long)(sv_mvdemo_maxsize.value * 1048576.0))
	{
		Con_Printf("mvdemo: %s reached sv_mvdemo_maxsize (%s MiB), stopping\n", mvd.path, sv_mvdemo_maxsize.string);
		mvd.stop_requested = true;
		mvd.stop_at = 0;
	}

out:
	MVD_RestoreGlobals(&saved);
	mvd.in_frame = false;
	if (wrote)
	{
		double dt = Sys_DirtyTime() - t0;
		mvd.cpu_acc += dt;
		mvd.cpu_frames++;
		if (mvd.cpu_max < dt)
			mvd.cpu_max = dt;
	}
	if (rgone)
		MVD_StopNow(false);
	else if (mvd.write_failed || forcetick)
		MVD_StopNow(true);
}

void SV_MVDemo_Frame(void)
{
#if defined(_DEBUG) || defined(MVDEMO_DEBUG)
	// global-state hygiene (01-engine-recorder.md section 17): a recorded
	// tick must leave the globals the real clients' frames use untouched
	mvd_savedglobals_t before, after;
	memset(&before, 0, sizeof(before));   // padding is compared too
	memset(&after, 0, sizeof(after));
	MVD_SaveGlobals(&before);
	MVD_Frame();
	MVD_SaveGlobals(&after);
	if (memcmp(&before, &after, sizeof(before)) || mvd.in_frame || mvd.inkey
	 || (mvd.rec && (host_client == mvd.rec || sv.writeentitiestoclient_client == mvd.rec))
	 || (mvd.key && (host_client == mvd.key || sv.writeentitiestoclient_client == mvd.key))
	 || (mvd.key && mvd.key->entitydatabase5))
		Sys_Error("SV_MVDemo_Frame: global state not restored (host_client %p/%p, msg %p/%p, clientnumber %i/%i, cliententitynumber %i/%i, client %p/%p, recorder %i/%i, in_frame %i, inkey %i)",
			(void *)before.host_client, (void *)after.host_client, (void *)before.msg, (void *)after.msg,
			before.clientnumber, after.clientnumber, before.cliententitynumber, after.cliententitynumber,
			(void *)before.client, (void *)after.client, before.recorder, after.recorder, mvd.in_frame, mvd.inkey);
#else
	MVD_Frame();
#endif
}

/*
=============================================================================

QC builtins (DP_SV_MVDEMO, 01-engine-recorder.md section 3.5)

=============================================================================
*/

// #644 entity() mvdemo_recorder: R, or world when not recording
void VM_SV_mvdemo_recorder(prvm_prog_t *prog)
{
	VM_SAFEPARMCOUNT(0, VM_SV_mvdemo_recorder);
	if (mvd.active && mvd.R > 0 && mvd.R < prog->num_edicts && !PRVM_EDICT_NUM(mvd.R)->free)
		VM_RETURN_EDICT(PRVM_EDICT_NUM(mvd.R));
	else
		VM_RETURN_EDICT(prog->edicts);
}

// #645 string(string cmd, string arg) mvdemo_command
void VM_SV_mvdemo_command(prvm_prog_t *prog)
{
	const char *cmd, *arg;
	const char *ret = "";

	VM_SAFEPARMCOUNT(2, VM_SV_mvdemo_command);
	cmd = PRVM_G_STRING(OFS_PARM0);
	arg = PRVM_G_STRING(OFS_PARM1);

	if (!strcmp(cmd, "setmatchid"))
	{
		// for the next start (file name + HDR); ignored while recording
		if (!mvd.active && !mvd.start_pending)
			dp_strlcpy(mvd.pending_matchid, arg, sizeof(mvd.pending_matchid));
	}
	else if (!strcmp(cmd, "start"))
	{
		// validated and reserved now, started at the top of the next
		// SV_SendClientMessages (never in the middle of a QC message)
		if (mvd.active || mvd.start_pending || mvd.in_frame)
			VM_Warning(prog, "mvdemo_command: start refused (%s)\n", mvd.in_frame ? "inside a recorded frame" : mvd.active ? "already recording" : "a start is pending");
		else if (SV_MVDemo_Start(NULL))
			ret = mvd.path;
	}
	else if (!strcmp(cmd, "stop"))
	{
		double delay = atof(arg);
		if (!(delay > 0))
			delay = 0;
		if (delay > 30)
			delay = 30;
		if (mvd.active)
		{
			double at = delay > 0 ? sv.time + delay : 0;
			// an earlier stop request wins
			if (!mvd.stop_requested || (mvd.stop_at && (!at || at < mvd.stop_at)))
				mvd.stop_at = at;
			mvd.stop_requested = true;
			ret = mvd.path;
		}
		else if (mvd.start_pending || mvd.autostart_armed)
		{
			// nothing was written yet: cancel the start
			mvd.start_pending = mvd.autostart_armed = false;
			mvd_wants_start = false;
		}
	}
	else if (!strcmp(cmd, "status"))
	{
		if (mvd.active)
			ret = mvd.path;
	}
	else if (!strcmp(cmd, "keyframe"))
	{
		if (mvd.active)
			mvd.key_requested = true;
	}
	else if (!strcmp(cmd, "matchid"))
	{
		if (mvd.active)
			ret = mvd.matchid;
	}
	else if (!strcmp(cmd, "lastfile"))
		ret = mvd_lastpath;
	else
		VM_Warning(prog, "mvdemo_command: unknown command \"%s\"\n", cmd);

	PRVM_G_INT(OFS_RETURN) = PRVM_SetTempString(prog, ret, strlen(ret));
}

/*
=============================================================================

Download refusal (recordings in progress, alias names)

=============================================================================
*/

static const char *MVD_LastComponent(const char *path)
{
	const char *slash = strrchr(path, '/');
	return slash ? slash + 1 : path;
}

static qbool MVD_IsAliasPath(const char *path)
{
	const char *p;
	for (p = path;*p;p++)
	{
		if (p[0] == '~' && p[1] >= '0' && p[1] <= '9')
			return true;
		if ((p[0] == '.' || p[0] == ' ') && (p[1] == '/' || !p[1]))
			return true;
	}
	return false;
}

// path lies in sv_mvdemo_partdir or in the partdir latched by the recording
// (compared with repeated slashes collapsed and case-insensitively)
static qbool MVD_DownloadInPartDir(const char *path)
{
	char norm[MAX_OSPATH], partdir[MAX_QPATH];
	const char *p;
	size_t n = 0;
	for (p = path;*p && n < sizeof(norm) - 1;p++)
		if (*p != '/' || (n > 0 && norm[n - 1] != '/'))
			norm[n++] = *p;
	norm[n] = 0;
	if (MVD_GetPartDir(partdir, sizeof(partdir)) && MVD_PathInDir(norm, partdir))
		return true;
	if (mvd.partdir[0] && MVD_PathInDir(norm, mvd.partdir))
		return true;
	return false;
}

qbool SV_MVDemo_DownloadRefused(const char *path, const char **reason)
{
	size_t l;

	*reason = NULL;
	// names Win32 resolves to another file (trailing dots or spaces of a
	// component, 8.3 short names like 2026-1~1.DEM) are refused outright, so
	// the name checks below cannot be bypassed with an alias
	if (MVD_IsAliasPath(path))
	{
		*reason = "file name not allowed";
		return true;
	}
	// a recording in progress (this or another server process on the same
	// directory) has a temporary .part name until it is complete
	l = strlen(path);
	if (l >= 5 && !strcasecmp(path + l - 5, ".part"))
	{
		*reason = "multiview demo is still being recorded";
		return true;
	}
	// nothing under sv_mvdemo_partdir (current or latched) is ever sent
	if (MVD_DownloadInPartDir(path))
	{
		*reason = "multiview demo is still being recorded";
		return true;
	}
	// the file being recorded (or reserved for a pending start) is never
	// sent, whatever the path spelling (demos/mv//x.dem, DEMOS/MV/x.dem,
	// demos//mv/x.dem, after a sv_mvdemo_dir change): compare last path components
	if ((mvd.active || mvd.start_pending) && mvd.path[0] && !strcasecmp(MVD_LastComponent(path), MVD_LastComponent(mvd.path)))
	{
		*reason = "multiview demo is still being recorded";
		return true;
	}
	return false;
}

/*
=============================================================================

Console commands

=============================================================================
*/

static void SV_MVDemo_Start_f(cmd_state_t *cmd)
{
	SV_LockThreadMutex();
	SV_MVDemo_Start(Cmd_Argc(cmd) > 1 ? Cmd_Argv(cmd, 1) : NULL);
	SV_UnlockThreadMutex();
}

static void SV_MVDemo_Stop_f(cmd_state_t *cmd)
{
	SV_LockThreadMutex();
	if (mvd.active)
	{
		Con_Printf("mvdemo: stopping %s\n", mvd.path);
		SV_MVDemo_RequestStop();
	}
	else if (mvd.start_pending)
	{
		mvd.start_pending = false;
		mvd_wants_start = false;
		Con_Printf("mvdemo: pending start of %s cancelled\n", mvd.path);
	}
	else if (mvd.autostart_armed)
	{
		mvd.autostart_armed = false;
		mvd_wants_start = false;
		Con_Printf("mvdemo: auto-start cancelled for this map\n");
	}
	else
		Con_Printf("mvdemo: not recording\n");
	SV_UnlockThreadMutex();
}

static void SV_MVDemo_Status_f(cmd_state_t *cmd)
{
	double duration, avg;
	unsigned long long size;
	SV_LockThreadMutex();
	if (!mvd.active)
	{
		if (mvd.start_pending)
			Con_Printf("mvdemo: start pending, will record to %s\n", mvd.path);
		else if (mvd.autostart_armed)
			Con_Printf("mvdemo: waiting for %i human player(s) to start recording\n", sv_mvdemo_minplayers.integer);
		else
			Con_Printf("mvdemo: not recording\n");
		if (mvd_lastpath[0])
			Con_Printf("mvdemo: last file %s (%llu bytes)\n", mvd_lastpath, mvd_lastsize);
		SV_UnlockThreadMutex();
		return;
	}
	size = MVD_Offset();
	duration = mvd.lasttime - mvd.start_time;
	avg = mvd.cpu_frames ? mvd.cpu_acc / mvd.cpu_frames : 0;
	Con_Printf("mvdemo: recording %s\n", mvd.path);
	Con_Printf("  matchid %s, R = %i, omniscient %i, framedivisor %i\n", mvd.matchid, mvd.R, mvd.omniscient, mvd.framedivisor);
	Con_Printf("  size %llu bytes, duration %.1f s, %u ticks, %i keyframes, %.0f bytes/s\n",
		size, duration, mvd.tick, mvd.numkeys, duration > 0 ? size / duration : 0.0);
	Con_Printf("  tick cpu mean %.0f us, max %.0f us (keyframe ticks included)\n", avg * 1000000.0, mvd.cpu_max * 1000000.0);
	Con_Printf("  keyframe cpu last %.0f us, max %.0f us; size last %i bytes (%i parts), max %i bytes\n",
		mvd.key_cpu_last * 1000000.0, mvd.key_cpu_max * 1000000.0, mvd.key_bytes_last, mvd.key_parts_last, mvd.key_bytes_max);
	if (mvd.stop_requested)
		Con_Printf("  stop requested\n");
	SV_UnlockThreadMutex();
}

static void SV_MVDemo_Prune_f(cmd_state_t *cmd)
{
	SV_LockThreadMutex();
	if (!(sv_mvdemo_maxage.value > 0))   // also NaN
		Con_Printf("mvdemo: sv_mvdemo_maxage is not positive, demos are kept forever\n");
	else
		MVD_Prune();
	SV_UnlockThreadMutex();
}

void SV_MVDemo_Init(void)
{
	mvd_mempool = Mem_AllocPool("mvdemo", 0, NULL);
	Cvar_RegisterVariable(&sv_mvdemo);
	Cvar_RegisterVariable(&sv_mvdemo_keyframe_interval);
	Cvar_RegisterVariable(&sv_mvdemo_dir);
	Cvar_RegisterVariable(&sv_mvdemo_nameformat);
	Cvar_RegisterVariable(&sv_mvdemo_framedivisor);
	Cvar_RegisterVariable(&sv_mvdemo_omniscient);
	Cvar_RegisterVariable(&sv_mvdemo_minplayers);
	Cvar_RegisterVariable(&sv_mvdemo_maxsize);
	Cvar_RegisterVariable(&sv_mvdemo_partdir);
	Cvar_RegisterVariable(&sv_mvdemo_maxage);
	Cmd_AddCommand(CF_SERVER, "mvdemo_start", SV_MVDemo_Start_f, "start recording a multiview demo now (optional argument: match id used in the file name)");
	Cmd_AddCommand(CF_SERVER, "mvdemo_stop", SV_MVDemo_Stop_f, "stop the multiview demo recording at the end of the current frame");
	Cmd_AddCommand(CF_SERVER, "mvdemo_status", SV_MVDemo_Status_f, "print the state of the multiview demo recorder");
	Cmd_AddCommand(CF_SERVER, "mvdemo_prune", SV_MVDemo_Prune_f, "delete multiview demos and leftover .part files older than sv_mvdemo_maxage days now (never the current recording)");
}
