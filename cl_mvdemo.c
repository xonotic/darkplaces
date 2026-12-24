/*
Copyright (C) 2026 DarkPlaces contributors

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
*/

// cl_mvdemo.c -- multiview (MVD1) demo playback
//
// The header, the trailer index and the keyframes, the side records (POV,
// ROSTER, OWNERS, PRIV), applying the point of view of the watched player,
// and seeking to a keyframe. The generic playback (speed, pause, prescan,
// seeking by fast-forward, end pause) is in cl_demo_play.c, which calls the
// CL_MVDemo_ hooks here; see doc/demo-playback.md.
//
// The byte format is defined in doc/mvdemo/00-format.md. Every hook is inert
// unless a valid multiview header was read, so live play and ordinary demos
// are unaffected.

#include "quakedef.h"
#include "cl_mvdemo.h"

#define MVD_MAGIC               "MVD1"
#define MVD_FOOTER_MAGIC        "1DVM"
#define MVD_VERSION_MAJOR       1
enum { MVD_HDR = 0x01, MVD_POV = 0x02, MVD_ROSTER = 0x03, MVD_PRIV = 0x04,
       MVD_KEY = 0x05, MVD_IDX = 0x06, MVD_OWNERS = 0x07, MVD_FOOTER = 0x7F };
#define MVD_MAX_SVC             NET_MAXMESSAGE           // 65536, base record payload limit
#define MVD_MAX_RECORD_PAYLOAD  (NET_MAXMESSAGE + 64)    // 65600, 00 section 3.1
#define MVD_HDR_MIN_PAYLOAD     (5 + 28)                 // magic + type + fixed HDR body
#define MVD_FOOTER_SIZE         48
#define MVD_FOOTER_LEN          32
#define MVD_IDX_MAX_PER_RECORD  4000
#define MVD_MAX_SLOTS           255
#define MVD_MAX_ROSTER_COUNT    510
#define MVD_MAX_OWNERS_COUNT    13116
#define MVD_SNAP_DIST           256.0f                   // origin jump per tick above which the view does not lerp

// POV fieldbits (00 section 5.2)
#define MVD_POVF_ORIGIN    0x0001
#define MVD_POVF_VIEWOFS   0x0002
#define MVD_POVF_VANGLE    0x0004
#define MVD_POVF_VELOCITY  0x0008
#define MVD_POVF_PUNCHANG  0x0010
#define MVD_POVF_PUNCHVEC  0x0020
#define MVD_POVF_POVFLAGS  0x0040
#define MVD_POVF_DAMAGE    0x0080
#define MVD_POVF_STATS     0x0100
#define MVD_POVF_VIEWENT   0x0200
#define MVD_POVF_RESERVED  0x7C00
#define MVD_POVF_ENTRYFULL 0x8000
// POV / ROSTER / OWNERS record flags
#define MVD_RECF_FULL      0x01
#define MVD_RECF_CONT      0x02
// POVFLAGS
#define MVD_PF_ONGROUND 0x01
#define MVD_PF_INWATER  0x02
#define MVD_PF_SNAP     0x04
#define MVD_PF_BOT      0x08
#define MVD_PF_BEGUN    0x10
// ROSTER events and cflags
#define MVD_REV_STATE      0
#define MVD_REV_CONNECT    1
#define MVD_REV_DISCONNECT 2
#define MVD_REV_CHANGE     3
#define MVD_CF_BOT      0x01
#define MVD_CF_BEGUN    0x02
#define MVD_CF_OBSERVER 0x04
// KEY flags
#define MVD_KF_LAST     0x01
// OWNERS kinds
enum { MVD_OWN_VIEWMODEL = 0, MVD_OWN_EXTERIOR = 1, MVD_OWN_DRAWONLY = 2, MVD_OWN_NODRAW = 3, MVD_OWN_KINDS = 4 };

static void CL_Demo_POV_c(cvar_t *var);

static cvar_t cl_demo_pov = {CF_CLIENT, "cl_demo_pov", "0", "multiview demo: entity number (slot + 1) of the player to watch, 0 = free camera; applied at the next frame (see cl_demo_pov_active); reset to 0 by playdemo"};
static cvar_t cl_demo_pov_auto = {CF_CLIENT | CF_ARCHIVE, "cl_demo_pov_auto", "1", "multiview demo: when cl_demo_pov is 0 once the match state is known, watch the first active player"};
static cvar_t cl_demo_pov_follow = {CF_CLIENT, "cl_demo_pov_follow", "1", "multiview demo: when the watched player leaves, 1 = watch the next player, 0 = free camera"};
static cvar_t cl_demo_seek_ffmax = {CF_CLIENT | CF_ARCHIVE, "cl_demo_seek_ffmax", "0", "forward multiview demo seeks shorter than this many seconds fast-forward without loading a keyframe; 0 = max(keyframe interval, 5)"};

// read-only mirrors, set by the engine only
static cvar_t cl_demo_multiview = {CF_CLIENT | CF_READONLY, "cl_demo_multiview", "0", "1 while a multiview demo is playing (read-only)"};
static cvar_t cl_demo_keyframes = {CF_CLIENT | CF_READONLY, "cl_demo_keyframes", "", "multiview demo: space separated keyframe times in seconds from the start (read-only)"};
static cvar_t cl_demo_mvstarttime = {CF_CLIENT | CF_READONLY, "cl_demo_mvstarttime", "0", "multiview demo: server time at demo time 0, 0 = unknown; also right during a seek (read-only)"};
static cvar_t cl_demo_mvmatchid = {CF_CLIENT | CF_READONLY, "cl_demo_mvmatchid", "", "multiview demo: match id from the demo header (read-only)"};
static cvar_t cl_demo_mvfile = {CF_CLIENT | CF_READONLY, "cl_demo_mvfile", "", "multiview demo: path of the demo file being played, for QC to read data the server stored in it (read-only)"};
static cvar_t cl_demo_mvslots = {CF_CLIENT | CF_READONLY, "cl_demo_mvslots", "", "multiview demo: selectable players as entnum:generation:flags (flags 1 = bot, 2 = observer), ascending (read-only)"};
static cvar_t cl_demo_pov_serial = {CF_CLIENT | CF_READONLY, "cl_demo_pov_serial", "0", "multiview demo: incremented on every change of the watched player (read-only)"};
static cvar_t cl_demo_pov_active = {CF_CLIENT | CF_READONLY, "cl_demo_pov_active", "0", "multiview demo: entity number of the player actually watched this frame, 0 = free camera (read-only)"};

extern float v_dmg_time; // view.c, damage kick of the previous player

typedef struct mvd_povsample_s
{
	float time;                 // absolute svc time this sample is valid at
	float origin[3];
	float view_ofs[3];
	float v_angle[3];
	float velocity[3];
	float punchangle[3];
	float punchvector[3];
	unsigned short povflags;    // MVD_PF_*
	unsigned short pad;
} mvd_povsample_t;

typedef struct mvd_slot_s
{
	unsigned char active;       // occupied per ROSTER
	unsigned char cflags;       // MVD_CF_*
	unsigned char colors;
	unsigned char npov;         // 0 = no POV state, 1 = one sample, 2 = two samples
	unsigned short generation;
	unsigned short viewent;     // effective view entity: the newer of a POV VIEWENT change and a PRIV setview; 0 = first person
	unsigned short camera;      // last POV VIEWENT value (0 = first person)
	float team;                 // raw edict team
	unsigned char seen_in_full; // scratch for FULL POV chains
	unsigned char pad[3];
	char name[MAX_SCOREBOARDNAME];
	mvd_povsample_t s[2];       // s[0] newest, s[1] previous
	int stats[MAX_CL_STATS];    // absolute values (00 5.2.1)
} mvd_slot_t;

typedef enum mvd_keykind_e { MVD_KEYKIND_KEY = 0, MVD_KEYKIND_RESTART = 1 } mvd_keykind_t;
typedef struct mvd_key_s
{
	float time;                 // absolute svc time
	unsigned int tick;
	unsigned int key_id;        // index in the file's keyframe index; unused for RESTART
	unsigned int kind;          // mvd_keykind_t
	fs_offset_t offset;         // record start (length field)
} mvd_key_t;

typedef struct cl_mvdemo_s
{
	mempool_t *pool;

	// ---- per file: set by CL_MVDemo_Open, cleared by CL_MVDemo_Close ----
	// (the times, data_start and file_end are in demoplay, cl_demo_play.c)
	qbool open;                 // a demo file is attached
	qbool active;               // a valid multiview header was parsed: multiview mode
	int version_major, version_minor, hdrflags, maxclients, recorder_entnum, protocol, num_stats;
	float tick_interval, keyinterval;
	qbool has_trailer;          // the index came from a valid FOOTER
	qbool scan_at_trailer;      // the prescan stopped at a trailer that failed validation
	int scan_open_key;          // prescan: index in keys[] of the KEY whose LAST part is missing, or -1
	unsigned int scan_open_part;
	char matchid[64], mapname[64], hostname[128], engine[128], date_utc[32];
	mvd_key_t *keys;            // keys[0] = RESTART {start_time, data_start}; then KEYs by time
	int numkeys, maxkeys;

	// ---- match state: reset by CL_MVDemo_ResetMatch ----
	mvd_slot_t *slots;          // [maxclients]
	unsigned short (*owners)[MVD_OWN_KINDS]; // [MAX_EDICTS] owner entnum per kind, 0 = none
	int numowners;              // count of non-zero pairs
	unsigned int pov_full_tick; qbool pov_full_open;       // FULL POV chain tracking
	unsigned int pov_full_done_tick; qbool pov_full_done;  // tick of the last complete FULL POV chain
	unsigned int roster_full_tick; qbool roster_full_open; // FULL ROSTER chain tracking
	unsigned char roster_listed[MVD_MAX_SLOTS];
	unsigned int owners_full_tick; qbool owners_full_open; // FULL OWNERS chain tracking
	unsigned int roster_synced_tick; qbool roster_synced;  // tick of the last complete FULL ROSTER
	qbool synced;               // a FULL ROSTER and a complete FULL POV chain of one tick were parsed
	int basestats[MVD_POV_STAT_LIMIT]; // the recorder's own stats from the base stream
	int base_viewentity, base_playerentity; // what a base svc_setview would have set
	float last_pov_time;        // time of the last POV record parsed (pacing diagnostics)

	// ---- view selection ----
	int pov;                    // watched slot index, or -1 = free camera
	unsigned short pov_generation; // generation of the watched occupant
	int pov_serial;             // ++ on every effective change
	qbool pov_autopicked;       // cl_demo_pov_auto was used in this playback
	qbool pov_cvar_guard;       // set while the engine writes cl_demo_pov
	qbool pov_request_pending;  // cl_demo_pov was written by the user or QC
	float view_origin[3], view_velocity[3]; // lerped this frame, for CSQC_SetGlobals
	qbool view_valid;

	// ---- seek to a keyframe (02 section 13); the rest is in demoplay ----
	qbool seekable;             // false after an unexpected map change inside a multiview file
	qbool seek_in_key;          // the parts of a keyframe are being read (demoplay.seekstate is DEMOSEEK_FF)
	qbool seek_restarted;       // the running seek loaded a keyframe (or the start of the file)
	int seek_key;               // index in keys[] of the keyframe being loaded
	unsigned int seek_key_nextpart;

	// ---- cost of the side records (test observable, T-255) ----
	double side_ms_frame;       // this frame so far
	double side_ms_max, side_ms_sum;
	int side_frames;
	double frame_t0;            // CL_MVDemo_FrameBegin
	qbool frame_counted;

	// ---- damage events applied to the view (test observable) ----
	int dmg_count, dmg_last_save, dmg_last_take;

	// ---- PRIV parsing ----
	int priv_slot;              // >= 0 only while parsing a PRIV payload

	// ---- cvar mirror cache (Cvar_SetQuick only on change) ----
	int cv_pov_active, cv_pov_serial;
	char cv_slots[4096];
} cl_mvdemo_t;

static cl_mvdemo_t mvd;

static unsigned char mvd_recbuf[MVD_MAX_RECORD_PAYLOAD];
static sizebuf_t mvd_rec;
static mvd_slot_t mvd_scratchslot; // target for POV entries that are ignored

static void CL_MVDemo_ApplyViewEntity(void);
static void CL_MVDemo_ResolvePOV(void);
static void CL_MVDemo_ParseKEYPart(void);

/*
==============================================================================
Small helpers
==============================================================================
*/

static unsigned int MVD_U16(const unsigned char *p) { return p[0] | (p[1] << 8); }
static unsigned int MVD_U32(const unsigned char *p) { return (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24); }
static float MVD_F32(const unsigned char *p)
{
	union { unsigned int i; float f; } u;
	u.i = MVD_U32(p);
	return u.f;
}

/// u64 offset from the file; false if it does not fit fs_offset_t
static qbool MVD_U64(const unsigned char *p, fs_offset_t *out)
{
	unsigned int lo = MVD_U32(p), hi = MVD_U32(p + 4);
	if (sizeof(fs_offset_t) < 8 && hi)
		return false;
	if (hi & 0x80000000u)
		return false;
	*out = (fs_offset_t)(((unsigned long long)hi << 32) | lo);
	return true;
}

static void MVD_SetCvarIfChanged(cvar_t *var, const char *value)
{
	if (strcmp(var->string, value))
		Cvar_SetQuick(var, value);
}

static qbool MVD_Selectable(int slot)
{
	return mvd.active && slot >= 0 && slot < mvd.maxclients && mvd.slots[slot].active && mvd.slots[slot].npov > 0;
}

static float MVD_RelTime(float t)
{
	return demoplay.start_known ? t - demoplay.start_time : 0;
}

/*
==============================================================================
Index (02 section 6)
==============================================================================
*/

static void CL_MVDemo_AddKey(float time, unsigned int tick, unsigned int key_id, unsigned int kind, fs_offset_t offset)
{
	mvd_key_t *k;
	if (mvd.numkeys >= mvd.maxkeys)
	{
		mvd.maxkeys = mvd.maxkeys ? mvd.maxkeys * 2 : 64;
		mvd.keys = (mvd_key_t *)Mem_Realloc(mvd.pool, mvd.keys, mvd.maxkeys * sizeof(*mvd.keys));
	}
	k = &mvd.keys[mvd.numkeys++];
	k->time = time;
	k->tick = tick;
	k->key_id = key_id;
	k->kind = kind;
	k->offset = offset;
}

/// 00 sections 5.6, 5.8, 8.2. On failure the keys added here are dropped.
static qbool CL_MVDemo_ReadTrailer(qfile_t *f)
{
	unsigned char foot[MVD_FOOTER_SIZE], peek[5 + 9 + 16];
	fs_offset_t size = demoplay.file_size, idx_offset, pos, entoff;
	unsigned int key_count, entries = 0, first, count, i;
	float fstart, fend;
	qbool side, last = false;
	int len, got;
	const char *why = NULL;
	unsigned char *body;

	if (size < demoplay.data_start + MVD_FOOTER_SIZE)
	{
		why = "file too small for a trailer";
		goto fail;
	}
	if (FS_Seek(f, size - MVD_FOOTER_SIZE, SEEK_SET) || FS_Read(f, foot, MVD_FOOTER_SIZE) != MVD_FOOTER_SIZE)
	{
		why = "cannot read the footer";
		goto fail;
	}
	body = foot + 16;
	if (MVD_U32(foot) != (0x80000000u | MVD_FOOTER_LEN) || memcmp(body, MVD_MAGIC, 4) || body[4] != MVD_FOOTER
	 || body[5] != MVD_VERSION_MAJOR || memcmp(body + 28, MVD_FOOTER_MAGIC, 4))
	{
		why = "no valid footer";
		goto fail;
	}
	if (!MVD_U64(body + 8, &idx_offset))
	{
		why = "footer idx_offset out of range";
		goto fail;
	}
	key_count = MVD_U32(body + 16);
	fstart = MVD_F32(body + 20);
	fend = MVD_F32(body + 24);

	if (key_count == 0 && idx_offset == 0)
	{
		// terminated file without keyframes (00 5.8): nothing to index
		demoplay.file_end = size - MVD_FOOTER_SIZE;
	}
	else
	{
		if (idx_offset < demoplay.data_start || idx_offset >= size - MVD_FOOTER_SIZE)
		{
			why = "footer idx_offset outside the file";
			goto fail;
		}
		pos = idx_offset;
		while (!last)
		{
			len = CL_Demo_PeekRecord(f, pos, &side, peek, 5 + 9, &got);
			if (len < 0 || !side || len < 5 + 9 || len > MVD_MAX_RECORD_PAYLOAD || pos + 16 + len > size - MVD_FOOTER_SIZE
			 || memcmp(peek, MVD_MAGIC, 4) || peek[4] != MVD_IDX)
			{
				why = "bad IDX record";
				goto fail;
			}
			first = MVD_U32(peek + 5);
			count = MVD_U32(peek + 9);
			last = (peek[13] & 1) != 0;
			if (first != entries || count < 1 || count > MVD_IDX_MAX_PER_RECORD || (unsigned int)len < 5 + 9 + 16 * count)
			{
				why = "bad IDX first/count";
				goto fail;
			}
			if (entries + count > key_count)
			{
				why = "IDX holds more entries than the footer key_count";
				goto fail;
			}
			for (i = 0; i < count; i++)
			{
				unsigned char e[16];
				unsigned int tick;
				float t;
				if (FS_Read(f, e, 16) != 16)
				{
					why = "short IDX record";
					goto fail;
				}
				tick = MVD_U32(e);
				t = MVD_F32(e + 4);
				if (!MVD_U64(e + 8, &entoff) || entoff < demoplay.data_start || entoff >= idx_offset)
				{
					why = "IDX entry offset outside the data";
					goto fail;
				}
				if (mvd.numkeys > 1)
				{
					mvd_key_t *p = &mvd.keys[mvd.numkeys - 1];
					if (tick <= p->tick || t < p->time || entoff <= p->offset)
					{
						why = "IDX entries not ascending";
						goto fail;
					}
				}
				CL_MVDemo_AddKey(t, tick, entries + i, MVD_KEYKIND_KEY, entoff);
			}
			entries += count;
			pos += 16 + len;
		}
		if (entries != key_count)
		{
			why = "IDX entry count differs from the footer key_count";
			goto fail;
		}
		// spot-check the first and the last entry
		for (i = 0; i < 2; i++)
		{
			mvd_key_t *k = &mvd.keys[i ? mvd.numkeys - 1 : 1];
			len = CL_Demo_PeekRecord(f, k->offset, &side, peek, 5 + 15, &got);
			if (len < 5 + 15 + 1 || !side || got < 5 + 15 || memcmp(peek, MVD_MAGIC, 4) || peek[4] != MVD_KEY
			 || MVD_U32(peek + 5) != k->key_id || MVD_U16(peek + 17) != 0
			 || MVD_U32(peek + 9) != k->tick || MVD_F32(peek + 13) != k->time)
			{
				why = "IDX entry does not point at the first part of its KEY";
				goto fail;
			}
		}
		demoplay.file_end = idx_offset;
	}

	if (fstart != demoplay.start_time)
		Con_DPrintf("mvdemo: footer start_time %f differs from the header (%f)\n", fstart, demoplay.start_time);
	demoplay.end_time = fend;
	demoplay.times_valid = fend >= demoplay.start_time;
	mvd.has_trailer = true;
	return true;

fail:
	Con_DPrintf("mvdemo: trailer not used (%s), scanning the file\n", why);
	mvd.numkeys = 1;
	demoplay.file_end = demoplay.file_size;
	return false;
}

qbool CL_MVDemo_PrescanRecord(qfile_t *f, fs_offset_t pos, qbool side, int len)
{
	unsigned char peek[20];
	unsigned char type;
	int got;

	if (!mvd.active)
		return true;
	if (!side)
	{
		// a base record inside a keyframe: the key is invalid
		if (mvd.scan_open_key >= 0)
		{
			mvd.numkeys = mvd.scan_open_key;
			mvd.scan_open_key = -1;
		}
		return true;
	}
	got = min(len, (int)sizeof(peek));
	if (got > 0 && (FS_Seek(f, pos + 16, SEEK_SET) || FS_Read(f, peek, got) != got))
		return false;
	if (got < 5 || memcmp(peek, MVD_MAGIC, 4))
		return true; // foreign client to server record
	if (len > MVD_MAX_RECORD_PAYLOAD)
		return false;
	type = peek[4];
	if (type == MVD_IDX || type == MVD_FOOTER)
	{
		mvd.scan_at_trailer = true; // a trailer that failed validation: the data ends here
		return false;
	}
	if (type == MVD_KEY && got >= 20)
	{
		unsigned int key_id = MVD_U32(peek + 5), tick = MVD_U32(peek + 9), part = MVD_U16(peek + 17);
		float t = MVD_F32(peek + 13);
		if (part == 0)
		{
			if (mvd.scan_open_key >= 0)
				mvd.numkeys = mvd.scan_open_key; // previous key never got its LAST part
			mvd.scan_open_key = mvd.numkeys;
			mvd.scan_open_part = 0;
			CL_MVDemo_AddKey(t, tick, key_id, MVD_KEYKIND_KEY, pos);
		}
		else if (mvd.scan_open_key >= 0 && mvd.keys[mvd.scan_open_key].key_id == key_id && part == mvd.scan_open_part + 1)
			mvd.scan_open_part = part;
		else
		{
			// orphan or out of sequence part: the open key is broken
			if (mvd.scan_open_key >= 0)
				mvd.numkeys = mvd.scan_open_key;
			mvd.scan_open_key = -1;
		}
		if (mvd.scan_open_key >= 0 && (peek[19] & MVD_KF_LAST))
			mvd.scan_open_key = -1;
	}
	else if (mvd.scan_open_key >= 0)
	{
		mvd.numkeys = mvd.scan_open_key; // something interleaved: the key is invalid
		mvd.scan_open_key = -1;
	}
	return true;
}

/*
==============================================================================
Header and match state
==============================================================================
*/

static void CL_MVDemo_ResetMatch(void)
{
	if (mvd.slots)
		memset(mvd.slots, 0, mvd.maxclients * sizeof(*mvd.slots));
	if (mvd.owners)
		memset(mvd.owners, 0, MAX_EDICTS * sizeof(*mvd.owners));
	mvd.numowners = 0;
	mvd.pov_full_open = mvd.roster_full_open = mvd.owners_full_open = false;
	mvd.pov_full_tick = mvd.roster_full_tick = mvd.owners_full_tick = 0;
	memset(mvd.roster_listed, 0, sizeof(mvd.roster_listed));
	mvd.roster_synced = false;
	mvd.roster_synced_tick = 0;
	mvd.pov_full_done = false;
	mvd.pov_full_done_tick = 0;
	mvd.synced = false;
	memset(mvd.basestats, 0, sizeof(mvd.basestats));
	mvd.base_viewentity = mvd.base_playerentity = 0;
	mvd.last_pov_time = 0;
}

/// mvd_rec holds a complete HDR record (read position after the type byte).
/// at_open: the header peeked by CL_MVDemo_Open; otherwise a header seen
/// during playback, which must match the first one.
static void CL_MVDemo_ParseHDR(qbool at_open)
{
	int vmaj, vmin, flags, maxcl, rnum, protocol, num_stats;
	float tick_interval, keyinterval, start_time;
	char matchid[64], mapname[64], hostnm[128], engine[128], date_utc[32];

	vmaj = MSG_ReadByte(&mvd_rec);
	vmin = MSG_ReadByte(&mvd_rec);
	flags = (unsigned short)MSG_ReadShort(&mvd_rec);
	maxcl = MSG_ReadByte(&mvd_rec);
	MSG_ReadByte(&mvd_rec);
	rnum = (unsigned short)MSG_ReadShort(&mvd_rec);
	protocol = MSG_ReadLong(&mvd_rec);
	tick_interval = MSG_ReadFloat(&mvd_rec);
	keyinterval = MSG_ReadFloat(&mvd_rec);
	start_time = MSG_ReadFloat(&mvd_rec);
	num_stats = (unsigned short)MSG_ReadShort(&mvd_rec);
	MSG_ReadShort(&mvd_rec);
	// MSG_ReadString may write one byte past maxstring
	MSG_ReadString(&mvd_rec, matchid, sizeof(matchid) - 1);
	MSG_ReadString(&mvd_rec, mapname, sizeof(mapname) - 1);
	MSG_ReadString(&mvd_rec, hostnm, sizeof(hostnm) - 1);
	MSG_ReadString(&mvd_rec, engine, sizeof(engine) - 1);
	MSG_ReadString(&mvd_rec, date_utc, sizeof(date_utc) - 1);

	if (!at_open)
	{
		if (!mvd.active)
			return;
		if (vmaj != mvd.version_major || maxcl != mvd.maxclients || rnum != mvd.recorder_entnum || strcmp(matchid, mvd.matchid))
			Con_Printf("mvdemo: ignoring a second multiview header that differs from the first\n");
		return;
	}

	if (mvd_rec.badread)
	{
		Con_Printf("mvdemo: truncated multiview header; playing as a normal demo\n");
		return;
	}
	if (vmaj != MVD_VERSION_MAJOR)
	{
		Con_Printf("multiview demo version %d is not supported; playing as a normal demo\n", vmaj);
		return;
	}
	if (num_stats > MAX_CL_STATS)
	{
		Con_Printf("mvdemo: header num_stats %d > %d; playing as a normal demo\n", num_stats, MAX_CL_STATS);
		return;
	}
	if (maxcl < 1 || maxcl > MVD_MAX_SLOTS)
	{
		Con_Printf("mvdemo: header maxclients %d invalid; playing as a normal demo\n", maxcl);
		return;
	}
	if (rnum <= maxcl || rnum >= MAX_EDICTS)
	{
		Con_Printf("mvdemo: header recorder entity %d invalid (maxclients %d); playing as a normal demo\n", rnum, maxcl);
		return;
	}

	mvd.active = true;
	mvd.version_major = vmaj;
	mvd.version_minor = vmin;
	mvd.hdrflags = flags;
	mvd.maxclients = maxcl;
	mvd.recorder_entnum = rnum;
	mvd.protocol = protocol;
	mvd.num_stats = num_stats;
	mvd.tick_interval = tick_interval;
	mvd.keyinterval = keyinterval;
	demoplay.start_time = start_time;
	demoplay.start_known = true;
	dp_strlcpy(mvd.matchid, matchid, sizeof(mvd.matchid));
	dp_strlcpy(mvd.mapname, mapname, sizeof(mvd.mapname));
	dp_strlcpy(mvd.hostname, hostnm, sizeof(mvd.hostname));
	dp_strlcpy(mvd.engine, engine, sizeof(mvd.engine));
	dp_strlcpy(mvd.date_utc, date_utc, sizeof(mvd.date_utc));
	mvd.slots = (mvd_slot_t *)Mem_Alloc(mvd.pool, maxcl * sizeof(*mvd.slots));
	mvd.owners = (unsigned short (*)[MVD_OWN_KINDS])Mem_Alloc(mvd.pool, MAX_EDICTS * sizeof(*mvd.owners));
}

static void CL_MVDemo_SetKeyframesCvar(void)
{
	char *buf;
	size_t bufsize = 8192, used;
	int i, step;

	if (mvd.numkeys <= 1)
	{
		MVD_SetCvarIfChanged(&cl_demo_keyframes, "");
		return;
	}
	buf = (char *)Mem_Alloc(mvd.pool, bufsize);
	// list every key; when that gets too long, every 2nd, 4th, ...
	for (step = 1;; step *= 2)
	{
		used = 0;
		buf[0] = 0;
		for (i = 1; i < mvd.numkeys && used < 8000; i += step)
			used += dpsnprintf(buf + used, bufsize - used, "%s%.2f", used ? " " : "", MVD_RelTime(mvd.keys[i].time));
		if (used < 8000)
			break;
	}
	MVD_SetCvarIfChanged(&cl_demo_keyframes, buf);
	Mem_Free(buf);
}

void CL_MVDemo_Open(qfile_t *f, qbool *prescan)
{
	mempool_t *pool = mvd.pool;
	unsigned char head[4];
	unsigned int raw, len;

	CL_MVDemo_Close();
	memset(&mvd, 0, sizeof(mvd));
	mvd.pool = pool;
	mvd.open = true;
	mvd.pov = -1;
	mvd.priv_slot = -1;
	mvd.cv_pov_active = -1;
	mvd.cv_pov_serial = -1;
	mvd.seekable = true;
	mvd.scan_open_key = -1;
	mvd_rec.data = mvd_recbuf;
	mvd_rec.maxsize = sizeof(mvd_recbuf);
	mvd_rec.cursize = 0;

	// a new playdemo always starts with the free camera requested
	mvd.pov_cvar_guard = true;
	Cvar_SetQuick(&cl_demo_pov, "0");
	mvd.pov_cvar_guard = false;

	// peek the first record: a multiview file starts with its header
	if (FS_Read(f, head, 4) == 4)
	{
		raw = MVD_U32(head);
		len = raw & 0x7fffffffu;
		if ((raw & 0x80000000u) && len >= MVD_HDR_MIN_PAYLOAD && len <= MVD_MAX_RECORD_PAYLOAD
		 && !FS_Seek(f, 12, SEEK_CUR) && FS_Read(f, mvd_recbuf, len) == (fs_offset_t)len
		 && !memcmp(mvd_recbuf, MVD_MAGIC, 4) && mvd_recbuf[4] == MVD_HDR)
		{
			mvd_rec.cursize = len;
			MSG_BeginReading(&mvd_rec);
			mvd_rec.readcount = 5;
			CL_MVDemo_ParseHDR(true);
		}
	}

	CL_MVDemo_AddKey(demoplay.start_known ? demoplay.start_time : -1, 0, 0, MVD_KEYKIND_RESTART, demoplay.data_start);
	if (mvd.active)
	{
		CL_MVDemo_ResetMatch();
		// with a valid trailer the index and the length are known; without
		// one the file is always scanned, for its keyframes
		*prescan = !CL_MVDemo_ReadTrailer(f);
	}
}

void CL_MVDemo_OpenDone(void)
{
	char buf[32];

	if (mvd.scan_open_key >= 0)
		mvd.numkeys = mvd.scan_open_key; // LAST part missing
	mvd.scan_open_key = -1;
	mvd.keys[0].time = demoplay.start_known ? demoplay.start_time : -1;
	if (mvd.active && !mvd.has_trailer && !mvd.scan_at_trailer && demoplay.file_end < demoplay.file_size)
		Con_Printf("mvdemo: file truncated at %lld, playable up to %.1fs\n", (long long)demoplay.file_end,
			demoplay.times_valid ? demoplay.end_time - demoplay.start_time : 0.0f);

	Cvar_SetQuick(&cl_demo_multiview, mvd.active ? "1" : "0");
	CL_MVDemo_SetKeyframesCvar();
	dpsnprintf(buf, sizeof(buf), "%.6f", (mvd.active && demoplay.start_known) ? demoplay.start_time : 0.0f);
	Cvar_SetQuick(&cl_demo_mvstarttime, buf);
	Cvar_SetQuick(&cl_demo_mvmatchid, mvd.active ? mvd.matchid : "");
	Cvar_SetQuick(&cl_demo_mvfile, mvd.active ? cls.demoname : "");
	if (mvd.active)
		Con_DPrintf("mvdemo: multiview demo v%d.%d, %d slots, recorder %d, map %s, %d keyframes, length %.1fs%s\n",
			mvd.version_major, mvd.version_minor, mvd.maxclients, mvd.recorder_entnum, mvd.mapname,
			mvd.numkeys - 1, demoplay.times_valid ? demoplay.end_time - demoplay.start_time : 0.0f,
			mvd.has_trailer ? "" : " (scanned)");
}

void CL_MVDemo_Close(void)
{
	mempool_t *pool;

	if (!mvd.open)
		return;
	if (mvd.pool)
		Mem_EmptyPool(mvd.pool);
	pool = mvd.pool;
	memset(&mvd, 0, sizeof(mvd));
	mvd.pool = pool;
	mvd.pov = -1;
	mvd.priv_slot = -1;
	Cvar_SetQuick(&cl_demo_multiview, "0");
	Cvar_SetQuick(&cl_demo_keyframes, "");
	Cvar_SetQuick(&cl_demo_mvstarttime, "0");
	Cvar_SetQuick(&cl_demo_mvmatchid, "");
	Cvar_SetQuick(&cl_demo_mvfile, "");
	Cvar_SetQuick(&cl_demo_mvslots, "");
	Cvar_SetQuick(&cl_demo_pov_serial, "0");
	Cvar_SetQuick(&cl_demo_pov_active, "0");
}

qbool CL_MVDemo_Active(void)
{
	return mvd.active;
}

qbool CL_MVDemo_PastEnd(fs_offset_t recstart)
{
	return mvd.active && recstart + 16 > demoplay.file_end;
}

/*
==============================================================================
Side records (02 sections 7, 8)
==============================================================================
*/

qbool CL_MVDemo_NextIsSideRecord(void)
{
	qfile_t *f = cls.demofile;
	fs_offset_t pos = FS_Tell(f);
	unsigned char head[4];
	unsigned int raw;

	if (pos + 16 > demoplay.file_end)
		return false;
	// no read + seek back: in a deflated pk3 that restarts the decompression
	// whenever the 4 bytes cross the end of the read buffer
	if (FS_Peek(f, head, 4) != 4)
		return false;
	raw = MVD_U32(head);
	return (raw & 0x80000000u) && pos + 16 + (fs_offset_t)(raw & 0x7fffffffu) <= demoplay.file_end;
}

/// 00 5.2.1; on a bad index the read is marked bad and the record stops
static void CL_MVDemo_ReadStatsBlock(int *stats)
{
	int n, i, h, code, g, idx, prev = -1, v;

	n = (unsigned short)MSG_ReadShort(&mvd_rec);
	if (n > MAX_CL_STATS)
	{
		mvd_rec.badread = true;
		return;
	}
	for (i = 0; i < n && !mvd_rec.badread; i++)
	{
		h = MSG_ReadByte(&mvd_rec);
		code = h & 3;
		g = h >> 2;
		idx = (g == 63) ? MSG_ReadByte(&mvd_rec) : prev + 1 + g;
		if (mvd_rec.badread || idx <= prev || idx >= MAX_CL_STATS)
		{
			mvd_rec.badread = true;
			return;
		}
		switch (code)
		{
		case 0: v = 0; break;
		case 1: v = MSG_ReadByte(&mvd_rec); break;
		case 2: v = (short)MSG_ReadShort(&mvd_rec); break;
		default: v = MSG_ReadLong(&mvd_rec); break;
		}
		if (mvd_rec.badread)
			return;
		stats[idx] = v;
		prev = idx;
	}
}

/// item blink, face and flash state belongs to the previous player
static void CL_MVDemo_POVChanged(void)
{
	cl.olditems = cl.stats[STAT_ITEMS];
	cl.activeweapon = cl.stats[STAT_ACTIVEWEAPON];
	memset(cl.item_gettime, 0, sizeof(cl.item_gettime));
	cl.weapontime = cl.time;
	cl.faceanimtime = 0;
	cl.cshifts[CSHIFT_DAMAGE].percent = 0;
	cl.cshifts[CSHIFT_BONUS].percent = 0;
	v_dmg_time = 0;
}

static void MVD_ReadVec(float *v)
{
	v[0] = MSG_ReadFloat(&mvd_rec);
	v[1] = MSG_ReadFloat(&mvd_rec);
	v[2] = MSG_ReadFloat(&mvd_rec);
}

/// 00 section 5.2, 02 section 8.2
static void CL_MVDemo_ParsePOV(void)
{
	unsigned int tick, bits;
	float t, prev_tick_time, d[3];
	int rflags, count, i, slot, gen, dmg_save = 0, dmg_take = 0, ve;
	qbool valid, full, wasnew, dmg;
	mvd_slot_t *sl;
	mvd_povsample_t snew, sold;
	float dmg_from[3] = {0, 0, 0};
	vec3_t dmg_fromv;
	static int newstats[MAX_CL_STATS];

	tick = (unsigned int)MSG_ReadLong(&mvd_rec);
	t = MSG_ReadFloat(&mvd_rec);
	rflags = MSG_ReadByte(&mvd_rec);
	count = MSG_ReadByte(&mvd_rec);
	if (mvd_rec.badread)
		return;
	mvd.last_pov_time = t;

	if ((rflags & MVD_RECF_FULL) && !(mvd.pov_full_open && tick == mvd.pov_full_tick))
	{
		// first record of a FULL chain
		for (i = 0; i < mvd.maxclients; i++)
			mvd.slots[i].seen_in_full = 0;
		mvd.pov_full_tick = tick;
		mvd.pov_full_open = true;
	}
	// an entry absent at the previous tick means "unchanged at the previous tick"
	prev_tick_time = (cl.mtime[0] == (double)t) ? (float)cl.mtime[1] : t - mvd.tick_interval;
	if (prev_tick_time > t)
		prev_tick_time = t;

	for (i = 0; i < count; i++)
	{
		slot = MSG_ReadByte(&mvd_rec);
		gen = (unsigned short)MSG_ReadShort(&mvd_rec);
		bits = (unsigned short)MSG_ReadShort(&mvd_rec);
		if (mvd_rec.badread)
			break;
		if (bits & MVD_POVF_RESERVED)
		{
			// field sizes unknown: the rest of the record cannot be decoded
			Con_DPrintf("mvdemo: POV entry for slot %d at tick %u has reserved bits %04x\n", slot, tick, bits);
			break;
		}
		valid = slot < mvd.maxclients;
		full = (bits & MVD_POVF_ENTRYFULL) != 0;
		sl = valid ? &mvd.slots[slot] : &mvd_scratchslot;
		if (valid && !full && (sl->npov == 0 || gen != sl->generation))
			sl = &mvd_scratchslot; // no state for (slot, generation): ignore (00 5.2)
		wasnew = false;
		if (sl != &mvd_scratchslot && full)
			wasnew = sl->npov == 0 || gen != sl->generation;
		// the entry is decoded into snew / newstats and only applied to the
		// slot once it was read completely (a short entry changes nothing)
		sold = sl->s[0];
		if (full)
		{
			// every state field follows; stats not listed are 0
			memset(newstats, 0, sizeof(newstats));
			memset(&snew, 0, sizeof(snew));
			// the periodic FULL entries of an occupant that already has
			// state keep interpolating from its previous sample
			if (wasnew)
				sold = snew;
		}
		else
		{
			memcpy(newstats, sl->stats, sizeof(newstats));
			snew = sl->s[0];
		}
		if (sold.time < prev_tick_time)
			sold.time = prev_tick_time; // idle slot: hold its value until the previous tick
		snew.time = t;
		if (bits & MVD_POVF_ORIGIN)
			MVD_ReadVec(snew.origin);
		if (bits & MVD_POVF_VIEWOFS)
			MVD_ReadVec(snew.view_ofs);
		if (bits & MVD_POVF_VANGLE)
			MVD_ReadVec(snew.v_angle);
		if (bits & MVD_POVF_VELOCITY)
		{
			snew.velocity[0] = (short)MSG_ReadShort(&mvd_rec);
			snew.velocity[1] = (short)MSG_ReadShort(&mvd_rec);
			snew.velocity[2] = (short)MSG_ReadShort(&mvd_rec);
		}
		if (bits & MVD_POVF_PUNCHANG)
			MVD_ReadVec(snew.punchangle);
		if (bits & MVD_POVF_PUNCHVEC)
			MVD_ReadVec(snew.punchvector);
		if (bits & MVD_POVF_POVFLAGS)
			snew.povflags = (unsigned short)MSG_ReadShort(&mvd_rec);
		else
			snew.povflags &= ~MVD_PF_SNAP; // SNAP is per tick
		if (bits & MVD_POVF_DAMAGE)
		{
			// event, not state: applied below for the watched player only
			dmg_save = MSG_ReadByte(&mvd_rec);
			dmg_take = MSG_ReadByte(&mvd_rec);
			MVD_ReadVec(dmg_from);
			dmg = true;
		}
		else
			dmg = false;
		if (bits & MVD_POVF_STATS)
			CL_MVDemo_ReadStatsBlock(newstats);
		if (bits & MVD_POVF_VIEWENT)
			ve = (unsigned short)MSG_ReadShort(&mvd_rec);
		else
			ve = full ? 0 : -1; // ENTRYFULL lists every state field: absent = first person
		if (mvd_rec.badread)
			break; // partial entry: keep what was applied before it
		if (sl == &mvd_scratchslot)
			continue;
		memcpy(sl->stats, newstats, sizeof(sl->stats));
		if (wasnew)
		{
			// POV may precede ROSTER after a seek: trust ENTRYFULL
			sl->generation = gen;
			sl->npov = 0;
		}
		if (ve == slot + 1)
			ve = 0;
		if (wasnew)
			sl->viewent = sl->camera = 0;
		// the view entity is whichever changed last: the engine camera
		// (POV VIEWENT) or a QC setview to that player (PRIV); a periodic
		// FULL entry repeating an unchanged camera keeps a PRIV setview
		if (ve >= 0 && (ve != sl->camera || wasnew))
			sl->viewent = ve;
		if (ve >= 0)
			sl->camera = ve;

		sl->s[1] = sl->npov ? sold : snew;
		sl->s[0] = snew;
		sl->npov = min(sl->npov + 1, 2);
		VectorSubtract(sold.origin, snew.origin, d);
		if (wasnew || (snew.povflags & MVD_PF_SNAP) || DotProduct(d, d) > MVD_SNAP_DIST * MVD_SNAP_DIST)
			sl->s[1] = snew; // no lerp across teleports, respawns, fixangle
		if (rflags & MVD_RECF_FULL)
			sl->seen_in_full = 1;
		if (slot == mvd.pov && gen == mvd.pov_generation)
		{
			memcpy(cl.stats, sl->stats, sizeof(int[MVD_POV_STAT_LIMIT])); // overlay, 02 9.2
			if (wasnew)
				CL_MVDemo_POVChanged();
			// damage flash, kick and CSQC dmg_* globals (02 9.7); an
			// effect, so not while fast-forwarding a seek
			if (dmg && !CL_Demo_Seeking())
			{
				VectorCopy(dmg_from, dmg_fromv);
				V_ApplyDamage(dmg_save, dmg_take, dmg_fromv);
				mvd.dmg_count++;
				mvd.dmg_last_save = dmg_save;
				mvd.dmg_last_take = dmg_take;
			}
		}
	}
	if (mvd_rec.badread)
		Con_DPrintf("mvdemo: short or malformed POV record at tick %u\n", tick);

	if ((rflags & MVD_RECF_FULL) && !(rflags & MVD_RECF_CONT) && mvd.pov_full_open && tick == mvd.pov_full_tick)
	{
		// end of the FULL chain: slots not listed have no POV
		for (i = 0; i < mvd.maxclients; i++)
			if (!mvd.slots[i].seen_in_full)
				mvd.slots[i].npov = 0;
		mvd.pov_full_open = false;
		mvd.pov_full_done = true;
		mvd.pov_full_done_tick = tick;
		if (mvd.roster_synced && mvd.roster_synced_tick == tick)
			mvd.synced = true;
	}
}

/// 00 section 5.3, 02 section 8.3
static void CL_MVDemo_ParseROSTER(void)
{
	unsigned int tick;
	int rflags, count, i, slot, ev, gen, cflags, colors;
	float team;
	char name[MAX_SCOREBOARDNAME];
	mvd_slot_t *sl;

	tick = (unsigned int)MSG_ReadLong(&mvd_rec);
	MSG_ReadFloat(&mvd_rec);
	rflags = MSG_ReadByte(&mvd_rec);
	count = (unsigned short)MSG_ReadShort(&mvd_rec);
	if (mvd_rec.badread)
		return;
	if (count > MVD_MAX_ROSTER_COUNT)
	{
		Con_DPrintf("mvdemo: ROSTER count %d > %d at tick %u\n", count, MVD_MAX_ROSTER_COUNT, tick);
		return;
	}
	if ((rflags & MVD_RECF_FULL) && !(mvd.roster_full_open && tick == mvd.roster_full_tick))
	{
		memset(mvd.roster_listed, 0, sizeof(mvd.roster_listed));
		mvd.roster_full_tick = tick;
		mvd.roster_full_open = true;
	}
	for (i = 0; i < count; i++)
	{
		slot = MSG_ReadByte(&mvd_rec);
		ev = MSG_ReadByte(&mvd_rec);
		gen = (unsigned short)MSG_ReadShort(&mvd_rec);
		cflags = MSG_ReadByte(&mvd_rec);
		colors = MSG_ReadByte(&mvd_rec);
		team = MSG_ReadFloat(&mvd_rec);
		MSG_ReadString(&mvd_rec, name, sizeof(name) - 1);
		if (mvd_rec.badread)
		{
			Con_DPrintf("mvdemo: short ROSTER record at tick %u\n", tick);
			break;
		}
		if (slot >= mvd.maxclients)
			continue;
		sl = &mvd.slots[slot];
		mvd.roster_listed[slot] = 1;
		switch (ev)
		{
		case MVD_REV_CONNECT:
		case MVD_REV_STATE:
			if (gen != sl->generation)
			{
				// new occupant (a FULL STATE with another generation is a
				// disconnect of the old one plus a connect)
				memset(sl, 0, sizeof(*sl));
				sl->generation = gen;
			}
			sl->active = 1;
			sl->cflags = cflags;
			sl->colors = colors;
			sl->team = team;
			dp_strlcpy(sl->name, name, sizeof(sl->name));
			break;
		case MVD_REV_DISCONNECT:
			if (gen == sl->generation)
			{
				sl->active = 0;
				sl->npov = 0;
			}
			break;
		case MVD_REV_CHANGE:
			if (gen == sl->generation)
			{
				sl->cflags = cflags;
				sl->colors = colors;
				sl->team = team;
				dp_strlcpy(sl->name, name, sizeof(sl->name));
			}
			break;
		default:
			Con_DPrintf("mvdemo: unknown ROSTER event %d for slot %d at tick %u\n", ev, slot, tick);
			break;
		}
	}
	if ((rflags & MVD_RECF_FULL) && !(rflags & MVD_RECF_CONT) && mvd.roster_full_open && tick == mvd.roster_full_tick)
	{
		// end of the FULL chain: unlisted slots are empty
		for (i = 0; i < mvd.maxclients; i++)
			if (!mvd.roster_listed[i])
			{
				mvd.slots[i].active = 0;
				mvd.slots[i].npov = 0;
			}
		mvd.roster_full_open = false;
		mvd.roster_synced_tick = tick;
		mvd.roster_synced = true;
		if (mvd.pov_full_done && mvd.pov_full_done_tick == tick)
			mvd.synced = true;
	}
}

/// 00 section 5.7, 02 section 8.4
static void CL_MVDemo_ParseOWNERS(void)
{
	unsigned int tick;
	int rflags, count, i, ent, kind, owner;

	tick = (unsigned int)MSG_ReadLong(&mvd_rec);
	MSG_ReadFloat(&mvd_rec);
	rflags = MSG_ReadByte(&mvd_rec);
	count = (unsigned short)MSG_ReadShort(&mvd_rec);
	if (mvd_rec.badread)
		return;
	if (count > MVD_MAX_OWNERS_COUNT)
	{
		Con_DPrintf("mvdemo: OWNERS count %d > %d at tick %u\n", count, MVD_MAX_OWNERS_COUNT, tick);
		return;
	}
	if ((rflags & MVD_RECF_FULL) && !(mvd.owners_full_open && tick == mvd.owners_full_tick))
	{
		// only the first record of a FULL chain clears
		memset(mvd.owners, 0, MAX_EDICTS * sizeof(*mvd.owners));
		mvd.numowners = 0;
		mvd.owners_full_tick = tick;
		mvd.owners_full_open = true;
	}
	if (!(rflags & MVD_RECF_CONT))
		mvd.owners_full_open = false;
	for (i = 0; i < count; i++)
	{
		ent = (unsigned short)MSG_ReadShort(&mvd_rec);
		kind = MSG_ReadByte(&mvd_rec);
		owner = (unsigned short)MSG_ReadShort(&mvd_rec);
		if (mvd_rec.badread)
		{
			Con_DPrintf("mvdemo: short OWNERS record at tick %u\n", tick);
			break;
		}
		if (ent >= MAX_EDICTS || kind >= MVD_OWN_KINDS)
			continue;
		if ((mvd.owners[ent][kind] != 0) != (owner != 0))
			mvd.numowners += owner ? 1 : -1;
		mvd.owners[ent][kind] = owner;
	}
}

/*
==============================================================================
PRIV (02 section 10)
==============================================================================
*/

qbool CL_MVDemo_PrivAllowed(int cmd)
{
	switch (cmd)
	{
	case svc_nop:
	case svc_print:
	case svc_centerprint:
	case svc_stufftext:
	case svc_sound:
	case svc_stopsound:
	case svc_temp_entity:
	case svc_damage:
	case svc_updatestat:
	case svc_updatestatubyte:
	case svc_setview:
	case svc_setangle:
	case svc_particle:
	case svc_effect:
	case svc_effect2:
	case svc_pointparticles:
	case svc_pointparticles1:
	case svc_trailparticles:
		return true;
	default:
		return false;
	}
}

// A private stufftext of a recorded player runs on the playback client. With
// a stock csprogs (CSQC_Parse_StuffCmd = localcmd) this check is the only
// filter, so it is an allowlist: what Xonotic servers stuff for the HUD and
// temporary "_name" cvars, nothing that acts on the connection, the demo, the
// binds or the viewer's configuration.
#define MVD_PRIV_MAXTOKENS 4

static qbool MVD_PrivWordIs(const char *w, const char *name)
{
	return !strcasecmp(w, name);
}

// "_name" temporary cvar that is not the engine's, not archived and not the
// playback's own state (_cl_name, _cl_color, _cl_rate, _cl_mvdemo_state ...)
static qbool MVD_PrivTempCvarOK(const char *name)
{
	const char *c;
	cvar_t *var;
	if (name[0] != '_' || !name[1] || !strncasecmp(name, "_cl_", 4))
		return false;
	for (c = name; *c; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_'))
			return false;
	var = Cvar_FindVar(&cvars_all, name, ~0);
	if (var && (!(var->flags & CF_ALLOCATED) || (var->flags & CF_ARCHIVE)))
		return false;
	return true;
}

static qbool MVD_PrivCommandAllowed(char tok[MVD_PRIV_MAXTOKENS][MAX_INPUTLINE / 4], int n)
{
	if (n < 1)
		return true; // empty command
	if (MVD_PrivWordIs(tok[0], "echo") || MVD_PrivWordIs(tok[0], "infobar") || MVD_PrivWordIs(tok[0], "cl_particles_reloadeffects"))
		return true;
	if (MVD_PrivWordIs(tok[0], "defer"))
		return n == 2 && MVD_PrivWordIs(tok[1], "clear");
	if (MVD_PrivWordIs(tok[0], "set") || MVD_PrivWordIs(tok[0], "settemp"))
		return n == 3 && MVD_PrivTempCvarOK(tok[1]);
	if (MVD_PrivWordIs(tok[0], "cl_cmd") || MVD_PrivWordIs(tok[0], "qc_cmd_cl"))
	{
		// CSQC commands (HUD, announcements); its settemp only for temporaries
		if (n >= 2 && MVD_PrivWordIs(tok[1], "settemp"))
			return n == 4 && MVD_PrivTempCvarOK(tok[2]);
		return n >= 2;
	}
	return false;
}

qbool CL_MVDemo_PrivStuffAllowed(const char *text)
{
	static char tok[MVD_PRIV_MAXTOKENS][MAX_INPUTLINE / 4];
	const char *p = text;
	int n;
	size_t l;

	// split at ';' and newlines outside double quotes (as the command buffer
	// does) and check every command with its arguments
	// $cvar expansion could turn any word into another command
	if (strchr(text, '$'))
		goto refused;
	while (*p)
	{
		n = 0;
		for (;;)
		{
			while (*p == ' ' || *p == '\t' || *p == '\r')
				p++;
			if (!*p || *p == '\n' || *p == ';')
				break;
			l = 0;
			if (*p == '"')
			{
				p++;
				while (*p && *p != '"' && *p != '\n')
				{
					if (*p == '\\' && p[1] && p[1] != '\n')
						p++; // escaped character inside quotes
					if (n < MVD_PRIV_MAXTOKENS && l < sizeof(tok[0]) - 1)
						tok[n][l++] = *p;
					p++;
				}
				if (*p == '"')
					p++;
			}
			else
			{
				while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != ';' && *p != '"')
				{
					if (n < MVD_PRIV_MAXTOKENS && l < sizeof(tok[0]) - 1)
						tok[n][l++] = *p;
					p++;
				}
			}
			if (n < MVD_PRIV_MAXTOKENS)
				tok[n][l] = 0;
			n++;
		}
		// more tokens than kept: only commands that take any arguments pass
		if (!MVD_PrivCommandAllowed(tok, n < MVD_PRIV_MAXTOKENS ? n : MVD_PRIV_MAXTOKENS))
			goto refused;
		if (n > MVD_PRIV_MAXTOKENS && !(MVD_PrivWordIs(tok[0], "echo") || MVD_PrivWordIs(tok[0], "cl_cmd") || MVD_PrivWordIs(tok[0], "qc_cmd_cl")))
			goto refused;
		if (*p)
			p++; // ';' or newline
	}
	return true;
refused:
	Con_DPrintf("mvdemo: private stufftext \"%s\" refused\n", text);
	return false;
}

/// 00 section 5.4, 02 section 10.1
static void CL_MVDemo_ParsePRIV(void)
{
	unsigned int tick;
	int slot, gen, channel, n;

	tick = (unsigned int)MSG_ReadLong(&mvd_rec);
	MSG_ReadFloat(&mvd_rec);
	slot = MSG_ReadByte(&mvd_rec);
	gen = (unsigned short)MSG_ReadShort(&mvd_rec);
	channel = MSG_ReadByte(&mvd_rec);
	if (mvd_rec.badread || slot >= mvd.maxclients || slot != mvd.pov || gen != mvd.slots[slot].generation
	 || gen != mvd.pov_generation)
		return; // not the watched player: dropped
	if (channel == 2)
	{
		Con_DPrintf("mvdemo: private data for slot %d lost at tick %u\n", slot, tick);
		return;
	}
	if (channel != 0 && channel != 1)
		return;
	if (cls.protocol == PROTOCOL_QUAKEWORLD)
		return;
	n = mvd_rec.cursize - mvd_rec.readcount;
	if (n <= 0 || n > cl_message.maxsize)
		return;
	// cl_message is free: the last base record was parsed completely
	memcpy(cl_message.data, mvd_rec.data + mvd_rec.readcount, n);
	cl_message.cursize = n;
	MSG_BeginReading(&cl_message);
	mvd.priv_slot = slot;
	cl_parse_restricted = true;
	CL_ParseServerMessage();
	cl_parse_restricted = false;
	mvd.priv_slot = -1;
}

void CL_MVDemo_ParseErrorCleanUp(void)
{
	mvd.priv_slot = -1;
}

/*
==============================================================================
OWNERS: per-viewer visibility of legacy entities (02 section 9.6)
==============================================================================
*/

int CL_MVDemo_EntityVisibility(int n)
{
	const unsigned short *o;
	int P, ve;

	if (!mvd.active || mvd.numowners == 0 || n <= 0 || n >= MAX_EDICTS)
		return 0;
	o = mvd.owners[n];
	// the server compares with the client's own edict, not its camera
	P = mvd.pov >= 0 ? mvd.pov + 1 : 0;
	if (n == P)
		return 0; // never hide the player
	ve = mvd.pov >= 0 ? mvd.slots[mvd.pov].viewent : 0;
	if (o[MVD_OWN_NODRAW] && o[MVD_OWN_NODRAW] == P)
		return 1;
	if (o[MVD_OWN_DRAWONLY] && o[MVD_OWN_DRAWONLY] != P)
		return 1; // free camera (P = 0) hides every private entity
	if (o[MVD_OWN_VIEWMODEL])
	{
		if (o[MVD_OWN_VIEWMODEL] != P)
			return 1;
		if (ve > 0 && ve != P)
			return 1; // chase, vehicle or spectator view: no first person viewmodel
	}
	if (o[MVD_OWN_EXTERIOR] && o[MVD_OWN_EXTERIOR] == P)
		return 2;
	if (P && (ve == 0 || ve == P) && n < cl.max_entities && cl.entities[n].state_current.tagentity == P)
		return 2; // attached to the watched player's head (chat bubble, buff model)
	return 0;
}

qbool CL_MVDemo_ReadSideRecord(unsigned int len, fs_offset_t recstart)
{
	qfile_t *f = cls.demofile;
	unsigned char type;
	double t0;

	if (!mvd.active || len < 5)
	{
		// ordinary demo, or a foreign / unsupported record: skip as before
		FS_Seek(f, 12 + len, SEEK_CUR);
		return true;
	}
	if (FS_Seek(f, 12, SEEK_CUR) || FS_Read(f, mvd_recbuf, 5) != 5)
		goto shortread;
	if (memcmp(mvd_recbuf, MVD_MAGIC, 4))
	{
		// foreign client-to-server record (sv_autodemo_perclient 2 dump)
		FS_Seek(f, len - 5, SEEK_CUR);
		return true;
	}
	type = mvd_recbuf[4];
	if (mvd.seek_in_key && type != MVD_KEY)
	{
		// 00 5.5: nothing is interleaved inside a keyframe
		FS_Seek(f, len - 5, SEEK_CUR);
		CL_Demo_SeekAbort("record interleaved inside KEY");
		return cls.demoplayback && !CL_Demo_SeekWaiting();
	}
	if (len > MVD_MAX_RECORD_PAYLOAD)
	{
		Con_DPrintf("mvdemo: record type %d at %lld too large (%u bytes), skipped\n", type, (long long)recstart, len);
		FS_Seek(f, len - 5, SEEK_CUR);
		return true;
	}
	switch (type)
	{
	case MVD_HDR:
	case MVD_POV:
	case MVD_ROSTER:
	case MVD_OWNERS:
	case MVD_PRIV:
		break;
	case MVD_KEY:
		if (mvd.seek_in_key)
			break;
		// linear playback never reads keyframes
		FS_Seek(f, len - 5, SEEK_CUR);
		return true;
	default:
		// IDX and FOOTER (read at open), unknown types (00 section 4)
		FS_Seek(f, len - 5, SEEK_CUR);
		return true;
	}
	if (FS_Read(f, mvd_recbuf + 5, len - 5) != (fs_offset_t)(len - 5))
		goto shortread;
	mvd_rec.cursize = len;
	MSG_BeginReading(&mvd_rec);
	mvd_rec.readcount = 5;
	t0 = Sys_DirtyTime();
	switch (type)
	{
	case MVD_HDR:    CL_MVDemo_ParseHDR(false); break;
	case MVD_POV:    CL_MVDemo_ParsePOV(); break;
	case MVD_ROSTER: CL_MVDemo_ParseROSTER(); break;
	case MVD_OWNERS: CL_MVDemo_ParseOWNERS(); break;
	case MVD_PRIV:   CL_MVDemo_ParsePRIV(); break;
	case MVD_KEY:    CL_MVDemo_ParseKEYPart(); break;
	}
	if (type != MVD_KEY)
		mvd.side_ms_frame += (Sys_DirtyTime() - t0) * 1000.0;
	return cls.demoplayback && !CL_Demo_SeekWaiting();

shortread:
	if (!CL_Demo_End(recstart))
		CL_Disconnect();
	return false;
}

/*
==============================================================================
Point of view (02 sections 9, 11)
==============================================================================
*/

static void CL_MVDemo_ApplyViewEntity(void)
{
	int ve, pe;
	mvd_slot_t *sl;

	if (!mvd.active || !cl.entities)
		return;
	if (mvd.pov >= 0)
	{
		sl = &mvd.slots[mvd.pov];
		ve = sl->viewent ? sl->viewent : mvd.pov + 1;
		pe = (sl->viewent >= 1 && sl->viewent <= cl.maxclients) ? sl->viewent : mvd.pov + 1;
	}
	else
	{
		ve = mvd.recorder_entnum;
		pe = mvd.base_playerentity;
	}
	if (ve >= MAX_EDICTS)
		ve = mvd.recorder_entnum;
	if (ve >= cl.max_entities)
		CL_ExpandEntities(ve);
	if (mvd.recorder_entnum >= cl.max_entities)
		CL_ExpandEntities(mvd.recorder_entnum);
	cl.viewentity = ve;
	cl.playerentity = pe;
	cl.realplayerentity = mvd.recorder_entnum;
}

static void CL_MVDemo_SetPOV(int slot)
{
	if (slot == mvd.pov && (slot < 0 || mvd.slots[slot].generation == mvd.pov_generation))
		return;
	mvd.pov = slot;
	mvd.pov_generation = slot >= 0 ? mvd.slots[slot].generation : 0;
	mvd.pov_serial++;
	memcpy(cl.stats, slot >= 0 ? mvd.slots[slot].stats : mvd.basestats, sizeof(int[MVD_POV_STAT_LIMIT]));
	CL_MVDemo_POVChanged();
	CL_MVDemo_ApplyViewEntity();
	mvd.pov_cvar_guard = true;
	Cvar_SetValueQuick(&cl_demo_pov, slot + 1);
	mvd.pov_cvar_guard = false;
}

/// first selectable slot after "after" (slot index, -1 = from the start),
/// wrapping, never "except"; observers only if allowobservers. -1 = none.
static int CL_MVDemo_NextSlot(int after, int except, qbool allowobservers)
{
	int i, s;
	for (i = 1; i <= mvd.maxclients; i++)
	{
		s = (after + i) % mvd.maxclients;
		if (s < 0)
			s += mvd.maxclients;
		if (s == except || !MVD_Selectable(s))
			continue;
		if (!allowobservers && (mvd.slots[s].cflags & MVD_CF_OBSERVER))
			continue;
		return s;
	}
	return -1;
}

/// cl_demo_pov was written by the user or QC (02 11.4)
static void CL_MVDemo_ApplyPOVRequest(void)
{
	int v = cl_demo_pov.integer;

	if (v == 0)
		CL_MVDemo_SetPOV(-1);
	else if (v >= 1 && v <= mvd.maxclients && MVD_Selectable(v - 1))
		CL_MVDemo_SetPOV(v - 1);
	else if (v >= 1 && v <= mvd.maxclients && (!mvd.synced || CL_Demo_Seeking()))
		mvd.pov_request_pending = true; // keep: applied once the match state is known
	else
	{
		Con_Printf("cl_demo_pov: %i is not an active player\n", v);
		mvd.pov_cvar_guard = true;
		Cvar_SetValueQuick(&cl_demo_pov, mvd.pov + 1);
		mvd.pov_cvar_guard = false;
	}
}

/// 02 section 11.3: runs in CL_Demo_Frame only, so the watched player and
/// cl.stats change once per frame, before CSQC_UpdateView
static void CL_MVDemo_ResolvePOV(void)
{
	int next;

	if (mvd.pov_request_pending)
	{
		mvd.pov_request_pending = false;
		CL_MVDemo_ApplyPOVRequest();
	}
	if (mvd.synced && !CL_Demo_Seeking())
	{
		if (mvd.pov >= 0 && (!MVD_Selectable(mvd.pov) || mvd.slots[mvd.pov].generation != mvd.pov_generation))
		{
			// the watched player left, or the slot has a new occupant:
			// never silently attach to the new occupant
			next = cl_demo_pov_follow.integer ? CL_MVDemo_NextSlot(mvd.pov, mvd.pov, false) : -1;
			CL_MVDemo_SetPOV(next);
		}
		if (mvd.pov < 0 && !mvd.pov_request_pending && cl_demo_pov.integer == 0 && cl_demo_pov_auto.integer && !mvd.pov_autopicked)
		{
			next = CL_MVDemo_NextSlot(-1, -1, false);
			if (next >= 0)
			{
				CL_MVDemo_SetPOV(next);
				mvd.pov_autopicked = true;
			}
		}
	}
}

static void CL_Demo_POV_c(cvar_t *var)
{
	if (mvd.pov_cvar_guard)
		return; // the engine set it
	// only record the request: QC may set it from inside CSQC_UpdateView,
	// and the stats must not change in the middle of that frame
	mvd.pov_request_pending = true;
}

qbool CL_MVDemo_LerpPlayer(void)
{
	mvd_slot_t *sl;
	mvd_povsample_t *a, *b;
	float frac, d;
	int i;

	if (!mvd.active)
		return false;
	mvd.view_valid = false;
	if (mvd.pov < 0 || mvd.slots[mvd.pov].npov == 0)
	{
		// free camera: cl.viewangles belongs to the camera code
		cl.viewzoom = 1;
		VectorClear(cl.punchangle);
		VectorClear(cl.punchvector);
		VectorClear(cl.velocity);
		return true;
	}
	sl = &mvd.slots[mvd.pov];
	a = &sl->s[1];
	b = &sl->s[0];
	frac = (b->time > a->time) ? bound(0.0f, (float)((cl.time - a->time) / (b->time - a->time)), 1.0f) : 1.0f;
	if (sl->npov < 2)
		frac = 1;
	for (i = 0; i < 3; i++)
	{
		d = b->v_angle[i] - a->v_angle[i];
		if (d > 180)
			d -= 360;
		else if (d < -180)
			d += 360;
		cl.viewangles[i] = a->v_angle[i] + frac * d;
		cl.punchangle[i] = a->punchangle[i] + frac * (b->punchangle[i] - a->punchangle[i]);
		cl.punchvector[i] = a->punchvector[i] + frac * (b->punchvector[i] - a->punchvector[i]);
		cl.velocity[i] = a->velocity[i] + frac * (b->velocity[i] - a->velocity[i]);
		mvd.view_origin[i] = a->origin[i] + frac * (b->origin[i] - a->origin[i]);
		cl.mvelocity[0][i] = b->velocity[i]; // CL_ClientMovement_Replay copies it to movement_velocity
	}
	cl.viewzoom = max(sl->stats[STAT_VIEWZOOM], 2) / 255.0f;
	cl.onground = (b->povflags & MVD_PF_ONGROUND) != 0;
	cl.inwater = (b->povflags & MVD_PF_INWATER) != 0;
	// pmove_vel: the newest sample, as the stock path gives CSQC cl.movement_velocity
	// (= cl.mvelocity[0]), not the interpolated cl.velocity
	VectorCopy(b->velocity, mvd.view_velocity);
	mvd.view_valid = true;
	return true;
}

qbool CL_MVDemo_GetViewOrigin(vec3_t org, vec3_t vel)
{
	if (!mvd.active || !mvd.view_valid)
		return false;
	VectorCopy(mvd.view_origin, org);
	VectorCopy(mvd.view_velocity, vel);
	return true;
}

qbool CL_MVDemo_RedirectStat(int i, int value)
{
	if (!mvd.active)
		return false;
	if (i >= MVD_POV_STAT_LIMIT)
		return mvd.priv_slot >= 0; // base: written normally; private bytes: dropped
	if (mvd.priv_slot >= 0)
	{
		mvd.slots[mvd.priv_slot].stats[i] = value;
		if (mvd.priv_slot == mvd.pov)
			cl.stats[i] = value;
	}
	else
	{
		mvd.basestats[i] = value;
		if (mvd.pov < 0)
			cl.stats[i] = value;
	}
	return true;
}

void CL_MVDemo_BaseClientdataBegin(int *save)
{
	// parse on top of the recorder's own stats: stats the message does not
	// write must keep their base values, not take the watched player's
	memcpy(save, cl.stats, sizeof(int[MVD_POV_STAT_LIMIT]));
	memcpy(cl.stats, mvd.basestats, sizeof(int[MVD_POV_STAT_LIMIT]));
}

void CL_MVDemo_BaseClientdataEnd(const int *save)
{
	memcpy(mvd.basestats, cl.stats, sizeof(int[MVD_POV_STAT_LIMIT]));
	memcpy(cl.stats, mvd.pov >= 0 ? save : mvd.basestats, sizeof(int[MVD_POV_STAT_LIMIT]));
}

void CL_MVDemo_OnSetview(int ent)
{
	if (mvd.priv_slot >= 0)
	{
		// the watched player's own client switched its view (02 10.3)
		mvd.slots[mvd.priv_slot].viewent = ent == mvd.priv_slot + 1 ? 0 : ent;
		if (ent >= cl.max_entities)
			CL_ExpandEntities(ent);
		return;
	}
	mvd.base_viewentity = ent;
	if (ent >= 1 && ent <= cl.maxclients)
		mvd.base_playerentity = ent;
	if (ent >= cl.max_entities)
		CL_ExpandEntities(ent);
	// realplayerentity stays the recorder whatever a setview says, so
	// player_localnum never names a player (00 7.3)
	CL_MVDemo_ApplyViewEntity();
}

/*
==============================================================================
Frame, cvars, info
==============================================================================
*/

static int CL_MVDemo_CountSelectable(void)
{
	int i, n = 0;
	for (i = 0; i < mvd.maxclients; i++)
		if (MVD_Selectable(i))
			n++;
	return n;
}

/*
==============================================================================
State for menus, HUDs and tests (the generic part is in cl_demo_play.c)
==============================================================================
*/

void CL_MVDemo_UpdateCvars(void)
{
	char slots[sizeof(mvd.cv_slots)];
	size_t used;
	int i;

	if (!mvd.active)
		return;
	if (mvd.pov + 1 != mvd.cv_pov_active)
	{
		mvd.cv_pov_active = mvd.pov + 1;
		Cvar_SetValueQuick(&cl_demo_pov_active, mvd.cv_pov_active);
	}
	if (mvd.pov_serial != mvd.cv_pov_serial)
	{
		mvd.cv_pov_serial = mvd.pov_serial;
		Cvar_SetValueQuick(&cl_demo_pov_serial, mvd.cv_pov_serial);
	}
	used = 0;
	slots[0] = 0;
	for (i = 0; i < mvd.maxclients; i++)
		if (MVD_Selectable(i))
			used += dpsnprintf(slots + used, sizeof(slots) - used, "%s%d:%d:%d", used ? " " : "", i + 1, mvd.slots[i].generation,
				((mvd.slots[i].cflags & MVD_CF_BOT) ? 1 : 0) | ((mvd.slots[i].cflags & MVD_CF_OBSERVER) ? 2 : 0));
	if (strcmp(slots, mvd.cv_slots))
	{
		dp_strlcpy(mvd.cv_slots, slots, sizeof(mvd.cv_slots));
		Cvar_SetQuick(&cl_demo_mvslots, slots);
	}
}

const char *CL_MVDemo_InfoFields(void)
{
	static char line[256];
	char matchid[sizeof(mvd.matchid)];
	int i;

	dp_strlcpy(matchid, mvd.matchid, sizeof(matchid));
	for (i = 0; matchid[i]; i++)
		if (ISWHITESPACE(matchid[i]))
			matchid[i] = '_';
	dpsnprintf(line, sizeof(line), "active=%d pov=%d serial=%d synced=%d slots=%d keys=%d matchid=%s",
		mvd.active ? 1 : 0,
		mvd.active ? mvd.pov + 1 : 0,
		mvd.pov_serial,
		mvd.synced ? 1 : 0,
		mvd.active ? CL_MVDemo_CountSelectable() : 0,
		mvd.numkeys > 1 ? mvd.numkeys - 1 : 0,
		matchid);
	return line;
}

float CL_MVDemo_LastPOVTime(void)
{
	return mvd.last_pov_time;
}

qbool CL_MVDemo_InfoCommand(cmd_state_t *cmd)
{
	int i;
	const int *st;

	if (Cmd_Argc(cmd) >= 3 && !strcmp(Cmd_Argv(cmd, 1), "stats"))
	{
		// test hook: one line with a full stats array
		// "cl" = what the client uses, "base" = the recorder's own, N = slot entnum
		const char *which = Cmd_Argv(cmd, 2);
		char line[MAX_CL_STATS * 12 + 64];
		size_t used;
		int gen = 0, n;
		if (!strcmp(which, "cl"))
			st = cl.stats;
		else if (!strcmp(which, "base"))
		{
			if (!mvd.active)
			{
				Con_Printf("demo_info stats base: not a multiview demo\n");
				return true;
			}
			st = mvd.basestats;
		}
		else
		{
			i = atoi(which);
			if (!mvd.active || i < 1 || i > mvd.maxclients)
			{
				Con_Printf("demo_info stats: %s is not a player slot\n", which);
				return true;
			}
			st = mvd.slots[i - 1].stats;
			gen = mvd.slots[i - 1].generation;
		}
		// dpsnprintf returns -1 on truncation: never add that to used
		n = dpsnprintf(line, sizeof(line), "MVSTATS which=%.16s gen=%d", which, gen);
		used = n < 0 ? sizeof(line) - 1 : (size_t)n;
		for (i = 0; i < (st == mvd.basestats ? MVD_POV_STAT_LIMIT : MAX_CL_STATS) && used < sizeof(line) - 1; i++)
		{
			n = dpsnprintf(line + used, sizeof(line) - used, " %d", st[i]);
			if (n < 0)
				break;
			used += n;
		}
		Con_Printf("%s\n", line);
		return true;
	}

	if (Cmd_Argc(cmd) >= 2 && !strcmp(Cmd_Argv(cmd, 1), "owners"))
	{
		// test hook: every entity with an owner, what the watched player
		// gets (vis 0 normal, 1 hidden, 2 exterior only), and whether it
		// was linked into the last rendered scene
		int j, linked;
		Con_Printf("MVOWNERS pairs=%d pov=%d\n", mvd.numowners, mvd.pov + 1);
		for (i = 1; mvd.active && mvd.numowners && i < MAX_EDICTS; i++)
		{
			const unsigned short *o = mvd.owners[i];
			if (!o[0] && !o[1] && !o[2] && !o[3])
				continue;
			linked = 0;
			if (i < cl.num_entities)
				for (j = 0; j < r_refdef.scene.numentities; j++)
					if (r_refdef.scene.entities[j] == &cl.entities[i].render)
						linked = 1;
			Con_Printf("MVOWN ent=%d viewmodel=%d exterior=%d drawonly=%d nodraw=%d vis=%d active=%d linked=%d exteriorflag=%d\n",
				i, o[MVD_OWN_VIEWMODEL], o[MVD_OWN_EXTERIOR], o[MVD_OWN_DRAWONLY], o[MVD_OWN_NODRAW],
				CL_MVDemo_EntityVisibility(i), i < cl.num_entities ? cl.entities[i].state_current.active : 0, linked,
				i < cl.num_entities ? (cl.entities[i].render.flags & RENDER_EXTERIORMODEL) != 0 : 0);
		}
		return true;
	}

	if (Cmd_Argc(cmd) >= 2 && !strcmp(Cmd_Argv(cmd, 1), "index"))
	{
		// test hook: the keyframe index, one line per entry (entry 0 = restart from the file start)
		Con_Printf("MVINDEX count=%d source=%s file_end=%lld\n", mvd.numkeys, mvd.has_trailer ? "trailer" : "scan", (long long)demoplay.file_end);
		for (i = 0; i < mvd.numkeys; i++)
			Con_Printf("MVKEY %d kind=%s id=%u tick=%u time=%.6f offset=%lld\n", i,
				mvd.keys[i].kind == MVD_KEYKIND_RESTART ? "restart" : "key", mvd.keys[i].key_id, mvd.keys[i].tick,
				mvd.keys[i].time, (long long)mvd.keys[i].offset);
		return true;
	}
	return false;
}

qbool CL_MVDemo_Info(void)
{
	int i;
	mvd_slot_t *sl;

	if (!mvd.active)
		return false;
	Con_Printf("header: version %d.%d flags %d maxclients %d recorder %d protocol %d tick %g keyinterval %g start %.4f\n",
		mvd.version_major, mvd.version_minor, mvd.hdrflags, mvd.maxclients, mvd.recorder_entnum, mvd.protocol,
		mvd.tick_interval, mvd.keyinterval, demoplay.start_time);
	Con_Printf("header: matchid \"%s\" map \"%s\" host \"%s\" date %s engine \"%s\"\n", mvd.matchid, mvd.mapname, mvd.hostname, mvd.date_utc, mvd.engine);
	if (mvd.numkeys > 1)
		Con_Printf("index: %d keyframes from %s, first %.2f (tick %u) last %.2f (tick %u)\n", mvd.numkeys - 1,
			mvd.has_trailer ? "trailer" : "scan", MVD_RelTime(mvd.keys[1].time), mvd.keys[1].tick,
			MVD_RelTime(mvd.keys[mvd.numkeys - 1].time), mvd.keys[mvd.numkeys - 1].tick);
	else
		Con_Printf("index: no keyframes (%s)\n", mvd.has_trailer ? "trailer" : "scan");
	Con_Printf("view: pov %d (gen %d) request %d%s serial %d viewentity %d playerentity %d realplayerentity %d base view %d synced %d\n",
		mvd.pov + 1, mvd.pov_generation, cl_demo_pov.integer, mvd.pov_request_pending ? " pending" : "", mvd.pov_serial,
		cl.viewentity, cl.playerentity, cl.realplayerentity, mvd.base_viewentity, mvd.synced ? 1 : 0);
	Con_Printf("damage: cshift %g faceanimtime %.6f events %d last %d %d\n", cl.cshifts[CSHIFT_DAMAGE].percent, cl.faceanimtime,
		mvd.dmg_count, mvd.dmg_last_save, mvd.dmg_last_take);
	Con_Printf("owners: %d pairs\n", mvd.numowners);
	Con_Printf("sidecost: side records + CL_Demo_Frame, frames %d mean %.4f ms max %.4f ms\n", mvd.side_frames, mvd.side_frames ? mvd.side_ms_sum / mvd.side_frames : 0.0, mvd.side_ms_max);
	Con_Printf("seek: state %d%s target %.3f key %d seeks %d keyloads %d aborts %d key ms last %.1f max %.1f mean %.1f ff slices %d ms max %.2f mean %.2f record ms max %.2f\n",
		demoplay.seekstate == DEMOSEEK_PENDING ? 1 : mvd.seek_in_key ? 2 : demoplay.seekstate == DEMOSEEK_FF ? 3 : 0, // NONE, PENDING, KEY, FF
		mvd.seekable ? "" : " (not seekable)", demoplay.seekstate != DEMOSEEK_NONE ? MVD_RelTime(demoplay.seek_target) : 0.0f,
		mvd.seek_key, demoplay.seek_count, demoplay.restart_count, demoplay.aborts, demoplay.restart_ms_last, demoplay.restart_ms_max,
		demoplay.restart_count ? demoplay.restart_ms_sum / demoplay.restart_count : 0.0, demoplay.ff_slices, demoplay.ff_slice_ms_max,
		demoplay.ff_slices ? demoplay.ff_slice_ms_sum / demoplay.ff_slices : 0.0, demoplay.max_record_ms);
	for (i = 0; i < mvd.maxclients; i++)
	{
		sl = &mvd.slots[i];
		if (!sl->active && !sl->npov)
			continue;
		Con_Printf("slot %d: gen %d %s%s%s npov %d viewent %d team %g colors %d s0 %.6f s1 %.6f org %.1f %.1f %.1f health %d \"%s\"\n",
			i + 1, sl->generation, sl->active ? "active" : "gone", (sl->cflags & MVD_CF_BOT) ? " bot" : "",
			(sl->cflags & MVD_CF_OBSERVER) ? " observer" : "", sl->npov, sl->viewent, sl->team, sl->colors,
			sl->s[0].time, sl->s[1].time, sl->s[0].origin[0], sl->s[0].origin[1], sl->s[0].origin[2], sl->stats[STAT_HEALTH], sl->name);
	}
	return true;
}

static void CL_Demo_POVStep(int dir)
{
	int cur, i, s, n, cand;
	qbool obs;

	if (!cls.demoplayback || !mvd.active)
	{
		Con_Printf("not playing a multiview demo\n");
		return;
	}
	// positions 0 = free camera, 1..maxclients = slots; skip observers unless watching one
	cur = mvd.pov + 1;
	obs = mvd.pov >= 0 && (mvd.slots[mvd.pov].cflags & MVD_CF_OBSERVER);
	n = mvd.maxclients + 1;
	cand = 0;
	for (i = 1; i < n; i++)
	{
		s = ((cur + dir * i) % n + n) % n;
		if (s == 0)
		{
			cand = 0;
			break;
		}
		if (MVD_Selectable(s - 1) && (obs || !(mvd.slots[s - 1].cflags & MVD_CF_OBSERVER)))
		{
			cand = s;
			break;
		}
	}
	Cvar_SetValueQuick(&cl_demo_pov, cand);
}

static void CL_Demo_POVNext_f(cmd_state_t *cmd)
{
	CL_Demo_POVStep(1);
}

static void CL_Demo_POVPrev_f(cmd_state_t *cmd)
{
	CL_Demo_POVStep(-1);
}
void CL_MVDemo_FrameBegin(void)
{
	mvd.frame_t0 = Sys_DirtyTime();
	mvd.frame_counted = mvd.active && cls.signon == SIGNONS && !CL_Demo_Seeking();
	if (mvd.active && cls.signon == SIGNONS)
	{
		CL_MVDemo_ResolvePOV();
		CL_MVDemo_ApplyViewEntity();
		memcpy(cl.stats, mvd.pov >= 0 ? mvd.slots[mvd.pov].stats : mvd.basestats, sizeof(int[MVD_POV_STAT_LIMIT]));
	}
}

void CL_MVDemo_FrameEnd(void)
{
	// test observable (T-255): side records read this frame plus CL_Demo_Frame
	if (mvd.frame_counted)
	{
		mvd.side_ms_frame += (Sys_DirtyTime() - mvd.frame_t0) * 1000.0;
		mvd.side_frames++;
		mvd.side_ms_sum += mvd.side_ms_frame;
		mvd.side_ms_max = max(mvd.side_ms_max, mvd.side_ms_frame);
	}
	mvd.side_ms_frame = 0;
}

/*
==============================================================================
Seek to a keyframe (02 section 13)

cl_demo_play.c runs the seek; for a multiview demo a backward or far forward
seek starts at the keyframe before the target instead of the start of the
file, and finishes once the side records of the target tick were read.
==============================================================================
*/

qbool CL_MVDemo_SeekInKey(void)
{
	return mvd.seek_in_key;
}

qbool CL_MVDemo_Seekable(void)
{
	return mvd.seekable;
}

/// last index entry with time <= target (a KEY with the same time as the
/// restart entry wins); 0 = restart from the start of the file
static int CL_MVDemo_FindKey(double target)
{
	int lo = 0, hi = mvd.numkeys - 1, mid;
	while (lo < hi)
	{
		mid = (lo + hi + 1) / 2;
		if (mvd.keys[mid].time <= target)
			lo = mid;
		else
			hi = mid - 1;
	}
	return lo;
}

qbool CL_MVDemo_SeekToKey(double target)
{
	double cur = cl.mtime[0], ffmax;
	int k;

	if (!mvd.active)
		return false;
	ffmax = cl_demo_seek_ffmax.value > 0 ? cl_demo_seek_ffmax.value : max(mvd.keyinterval, 5);
	k = CL_MVDemo_FindKey(target);
	if (target >= cur && (mvd.keys[k].time <= cur || target - cur <= ffmax))
		return false; // forward within reach: read ahead without pacing
	mvd.seek_key = k;
	return true;
}

qbool CL_MVDemo_SeekRestart(fs_offset_t *start)
{
	mvd_key_t *k;

	if (!mvd.active)
		return false;
	k = &mvd.keys[mvd.seek_key];
	CL_MVDemo_ResetMatch(); // mvd.pov stays as the request
	*start = k->offset;
	mvd.seek_in_key = k->kind == MVD_KEYKIND_KEY;
	mvd.seek_key_nextpart = 0;
	mvd.seek_restarted = true;
	Con_DPrintf("demo_seek: loading %s %d at %.3f for %.3f\n", k->kind == MVD_KEYKIND_KEY ? "keyframe" : "from the start", mvd.seek_key,
		MVD_RelTime(k->time), MVD_RelTime(demoplay.seek_target));
	return true;
}

qbool CL_MVDemo_SeekRetry(void)
{
	mvd.seek_in_key = false;
	if (mvd.seek_key <= 0)
		return false;
	mvd.seek_key--; // down to the start of the file
	return true;
}

qbool CL_MVDemo_SeekReady(void)
{
	return !mvd.active || (!CL_MVDemo_NextIsSideRecord() && mvd.synced);
}

void CL_MVDemo_SeekFinish(void)
{
	int i;

	if (mvd.seek_restarted)
	{
		mvd.seek_restarted = false;
		Con_DPrintf("demo_seek: keyframe load %.1f ms\n", demoplay.restart_ms_last);
	}
	if (!mvd.active)
		return;
	for (i = 0; i < mvd.maxclients; i++)
		if (mvd.slots[i].npov)
			mvd.slots[i].s[1] = mvd.slots[i].s[0]; // no view lerp across the jump
	// the hold of ResolvePOV ends: the watched slot is bound to the
	// occupant it has at the target time
	if (mvd.pov >= 0 && MVD_Selectable(mvd.pov))
		mvd.pov_generation = mvd.slots[mvd.pov].generation;
	CL_MVDemo_ResolvePOV();
	CL_MVDemo_POVChanged();
	mvd.pov_serial++;
	CL_MVDemo_ApplyViewEntity();
	memcpy(cl.stats, mvd.pov >= 0 ? mvd.slots[mvd.pov].stats : mvd.basestats, sizeof(int[MVD_POV_STAT_LIMIT]));
}

qbool CL_MVDemo_OnMapChange(void)
{
	if (!mvd.active)
		return false;
	// 00 promises one map per file
	Con_Printf("mvdemo: unexpected map change inside a multiview demo; seeking disabled\n");
	mvd.seekable = false;
	CL_MVDemo_ResetMatch();
	return true;
}

/// 00 section 5.5, 02 section 13.4; mvd_rec holds a whole KEY record
static void CL_MVDemo_ParseKEYPart(void)
{
	unsigned int key_id, part;
	int kflags, n;

	key_id = (unsigned int)MSG_ReadLong(&mvd_rec);
	MSG_ReadLong(&mvd_rec); // tick
	MSG_ReadFloat(&mvd_rec);
	part = (unsigned short)MSG_ReadShort(&mvd_rec);
	kflags = MSG_ReadByte(&mvd_rec);
	n = mvd_rec.cursize - 20;
	if (mvd_rec.badread || n < 1 || n > cl_message.maxsize)
	{
		CL_Demo_SeekAbort("bad KEY part");
		return;
	}
	if (key_id != mvd.keys[mvd.seek_key].key_id || part != mvd.seek_key_nextpart)
	{
		CL_Demo_SeekAbort("KEY sequence broken");
		return;
	}
	mvd.seek_key_nextpart++;
	memcpy(cl_message.data, mvd_rec.data + 20, n);
	cl_message.cursize = n;
	MSG_BeginReading(&cl_message);
	CL_ParseServerMessage(); // normal (unrestricted) mode
	if (cls.signon != SIGNONS)
		Cbuf_Execute((cmd_local)->cbuf); // cl_begindownloads -> CL_VM_Init, synchronously
	if (!cls.demoplayback || !mvd.seek_in_key)
		return;
	if (kflags & MVD_KF_LAST)
	{
		if (cls.signon != SIGNONS)
		{
			CL_Demo_SeekAbort("KEY did not reach signon 4");
			return;
		}
		// continue with the FULL OWNERS/ROSTER/POV after the key
		mvd.seek_in_key = false;
		demoplay.slice_start = Sys_DirtyTime();
		CL_Demo_UpdateCvars();
	}
}

/// FNV-1a, for demo_statehash
static unsigned int MVD_Hash(unsigned int h, const void *data, size_t size)
{
	const unsigned char *p = (const unsigned char *)data;
	while (size--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

static unsigned int MVD_HashInt(unsigned int h, int v)
{
	unsigned char b[4];
	b[0] = v & 0xFF; b[1] = (v >> 8) & 0xFF; b[2] = (v >> 16) & 0xFF; b[3] = (v >> 24) & 0xFF;
	return MVD_Hash(h, b, 4);
}

static int MVD_Eighths(float v)
{
	return (int)floor(v * 8.0f + 0.5f);
}

unsigned int CL_MVDemo_StateHash(unsigned int total, char *tail, size_t tailsize)
{
	unsigned int hslots = 2166136261u;
	int i, j, nslots = 0;

	for (i = 0; mvd.active && i < mvd.maxclients; i++)
	{
		mvd_slot_t *sl = &mvd.slots[i];
		if (!sl->active && !sl->npov)
			continue;
		nslots++;
		hslots = MVD_HashInt(hslots, i);
		hslots = MVD_HashInt(hslots, sl->generation);
		hslots = MVD_HashInt(hslots, sl->active);
		hslots = MVD_HashInt(hslots, sl->npov ? 1 : 0);
		hslots = MVD_Hash(hslots, sl->stats, sizeof(sl->stats));
		for (j = 0; j < 3; j++)
			hslots = MVD_HashInt(hslots, MVD_Eighths(sl->s[0].origin[j]));
	}
	dpsnprintf(tail, tailsize, "slots=%08x/%d pov=%d", hslots, nslots, mvd.active ? mvd.pov + 1 : 0);
	return MVD_HashInt(total, hslots);
}

void CL_MVDemo_Init(void)
{
	mvd.pool = Mem_AllocPool("mvdemo", 0, NULL);
	mvd.pov = -1;
	mvd.priv_slot = -1;

	Cvar_RegisterVariable(&cl_demo_pov);
	Cvar_RegisterCallback(&cl_demo_pov, CL_Demo_POV_c);
	Cvar_RegisterVariable(&cl_demo_pov_auto);
	Cvar_RegisterVariable(&cl_demo_pov_follow);
	Cvar_RegisterVariable(&cl_demo_seek_ffmax);
	Cvar_RegisterVariable(&cl_demo_multiview);
	Cvar_RegisterVariable(&cl_demo_keyframes);
	Cvar_RegisterVariable(&cl_demo_mvstarttime);
	Cvar_RegisterVariable(&cl_demo_mvmatchid);
	Cvar_RegisterVariable(&cl_demo_mvfile);
	Cvar_RegisterVariable(&cl_demo_mvslots);
	Cvar_RegisterVariable(&cl_demo_pov_serial);
	Cvar_RegisterVariable(&cl_demo_pov_active);

	Cmd_AddCommand(CF_CLIENT, "demo_pov_next", CL_Demo_POVNext_f, "multiview demo: watch the next player (free camera between the last and the first)");
	Cmd_AddCommand(CF_CLIENT, "demo_pov_prev", CL_Demo_POVPrev_f, "multiview demo: watch the previous player (free camera between the last and the first)");
}
