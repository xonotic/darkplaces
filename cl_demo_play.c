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

// cl_demo_play.c -- demo playback controls for any demo
//
// Playback speed, pause with sound pause, fast playback muting, a prescan
// that gives the demo a length, seeking (a backward seek restarts the demo
// and fast-forwards without sounds or effects) and the end-of-demo pause.
// See doc/demo-playback.md. Every hook is inert unless cls.demoplayback is
// set, so live play is unaffected.

#include "quakedef.h"
#include "cl_demo_play.h"

#ifdef CONFIG_VIDEO_CAPTURE
extern cvar_t cl_capturevideo;
#endif

#define DEMO_MAX_SVC NET_MAXMESSAGE // largest server to client record payload

qbool cl_demo_suppress_oneshot_sounds;
qbool cl_demo_suppress_effects;
unsigned int cl_demo_dropped_sounds;

static void CL_Demo_Speed_c(cvar_t *var);

cvar_t cl_demo_speed = {CF_CLIENT, "cl_demo_speed", "1", "demo playback speed multiplier (0.01 to 64; not applied to timedemo); reset to 1 by playdemo"};
static cvar_t cl_demo_speed_mute = {CF_CLIENT | CF_ARCHIVE, "cl_demo_speed_mute", "4", "while playing a demo at cl_demo_speed >= this value, pause game sounds and drop one-shot sounds; 0 = never"};
static cvar_t cl_demo_endpause = {CF_CLIENT | CF_ARCHIVE, "cl_demo_endpause", "1", "a demo started with playdemo pauses on its last frame instead of disconnecting (not in timedemo, a startdemos loop, -demo or video capture)"};
static cvar_t cl_demo_prescan = {CF_CLIENT | CF_ARCHIVE, "cl_demo_prescan", "1", "scan demos when they are opened, so they get a length (cl_demo_length) and can be seeked backwards"};
static cvar_t cl_demo_skipstep = {CF_CLIENT | CF_ARCHIVE, "cl_demo_skipstep", "10", "default step in seconds for demo_skip"};
static cvar_t cl_demo_seekbudget = {CF_CLIENT | CF_ARCHIVE, "cl_demo_seekbudget", "0.02", "seconds of demo seek fast-forward work per rendered frame (at least one demo record per frame is read)"};
static cvar_t cl_demo_info_interval = {CF_CLIENT, "cl_demo_info_interval", "0", "print the demo_info MVINFO line every this many seconds of real time during demo playback; 0 = off"};

// read-only mirrors for menus, HUDs and tests
static cvar_t cl_demo_paused = {CF_CLIENT | CF_READONLY, "cl_demo_paused", "0", "1 while demo playback is paused (read-only mirror of pausedemo state)"};
static cvar_t cl_demo_time = {CF_CLIENT | CF_READONLY, "cl_demo_time", "0", "current demo time in seconds from the start of the demo (read-only)"};
static cvar_t cl_demo_length = {CF_CLIENT | CF_READONLY, "cl_demo_length", "0", "length of the playing demo in seconds, 0 = unknown (read-only)"};
static cvar_t cl_demo_seeking = {CF_CLIENT | CF_READONLY, "cl_demo_seeking", "0", "0 = no demo seek, 1 = seek pending or restarting the demo, 2 = fast-forwarding (read-only)"};
static cvar_t cl_demo_seektarget = {CF_CLIENT | CF_READONLY, "cl_demo_seektarget", "0", "target time of the pending or running demo seek, seconds from the start of the demo; 0 when idle (read-only)"};

typedef enum demo_seekstate_e
{
	DEMOSEEK_NONE,              // linear playback
	DEMOSEEK_PENDING,           // a restart starts next frame ("seeking" is drawn first)
	DEMOSEEK_FF                 // unpaced fast-forward to the target
} demo_seekstate_t;

typedef struct cl_demoplay_s
{
	mempool_t *pool;

	// ---- per file: set by CL_Demo_Play_Open, cleared by CL_Demo_Play_Close ----
	qbool open;                 // a demo file is attached
	float start_time, end_time; // absolute svc times
	qbool start_known;          // start_time is valid
	qbool times_valid;          // start/end known and monotonic: cl_demo_length is meaningful
	fs_offset_t data_start;     // file offset just after the cd-track line (= first record); a restart seeks here
	fs_offset_t file_size;
	fs_offset_t file_end;       // end of the records the prescan accepted (informational)
	unsigned char *csprogs;     // copy of the embedded csprogs, re-armed for every restart
	fs_offset_t csprogs_size;

	// ---- seek ----
	demo_seekstate_t seekstate;
	qbool seen_serverinfo;      // the first svc_serverinfo of linear playback was parsed
	qbool seek_pending;         // demo_seek was accepted, CL_Demo_SeekPlan has not taken it yet
	qbool seek_pending_abs;     // seek_pending_value is an absolute svc time (demo without valid times)
	double seek_pending_value;  // demo-relative target (or absolute, see above)
	double seek_target;         // absolute svc time of the running seek
	int pending_frames;
	double slice_start;         // Sys_DirtyTime at the start of this frame's seek work
	double seek_begin;          // Sys_DirtyTime when the running seek started (statistics)
	double restart_begin;       // Sys_DirtyTime when the restart started
	int seek_count, restart_count, aborts;
	double restart_ms_last, restart_ms_max, restart_ms_sum;
	qbool slice_restart;        // this frame's seek work included a restart
	int ff_slices;              // fast-forward frames without a restart
	double ff_slice_ms_max, ff_slice_ms_sum;
	double max_record_ms;       // slowest single record read during fast-forward
	double last_step;           // Sys_DirtyTime of the previous CL_Demo_SeekStep

	// ---- end of demo ----
	qbool at_end;               // end-of-demo pause is active
	qbool autopaused_at_end;    // the pause was set by CL_Demo_End, not by the user

	// ---- sound ----
	qbool sound_paused;         // last value passed to S_PauseGameSounds

	// ---- cvar mirror cache (Cvar_SetQuick only on change) ----
	int cv_paused, cv_seeking;
	char cv_time[32], cv_seektarget[32];
	double info_next;           // next cl_demo_info_interval print, host.realtime
} cl_demoplay_t;

static cl_demoplay_t demoplay;

// ladder used by demo_speedup / demo_speeddown
static const float cl_demo_speed_ladder[] = {0.125f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f, 16.0f};
#define CL_DEMO_SPEED_MIN 0.01f
#define CL_DEMO_SPEED_MAX 64.0f

static void CL_Demo_UpdateCvars(void);
static void CL_Demo_SeekFinish(void);

/*
==============================================================================
Small helpers
==============================================================================
*/

static unsigned int Demo_U32(const unsigned char *p) { return (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24); }
static float Demo_F32(const unsigned char *p)
{
	union { unsigned int i; float f; } u;
	u.i = Demo_U32(p);
	return u.f;
}

static float Demo_RelTime(float t)
{
	return demoplay.start_known ? t - demoplay.start_time : 0;
}

/*
==============================================================================
Speed, pause, sound
==============================================================================
*/

static void CL_Demo_Speed_c(cvar_t *var)
{
	// the callback runs again after Cvar_SetValueQuick; the clamped value is
	// in range, so the recursion ends there
	if (!(var->value >= CL_DEMO_SPEED_MIN)) // also catches NaN
		Cvar_SetValueQuick(var, CL_DEMO_SPEED_MIN);
	else if (var->value > CL_DEMO_SPEED_MAX)
		Cvar_SetValueQuick(var, CL_DEMO_SPEED_MAX);
	else
		CL_Demo_UpdateSoundState(); // fast playback mute threshold
}

static void CL_Demo_SetPausedCvar(void)
{
	int p = (cls.demoplayback && cls.demopaused) ? 1 : 0;
	if (p != demoplay.cv_paused)
	{
		demoplay.cv_paused = p;
		Cvar_SetQuick(&cl_demo_paused, p ? "1" : "0");
	}
}

void CL_Demo_UpdateSoundState(void)
{
	qbool mute, want_pause;

	if (!cls.demoplayback)
		return; // never touches live play

	mute = !cls.timedemo && cl_demo_speed_mute.value > 0 && cl_demo_speed.value >= cl_demo_speed_mute.value;
	cl_demo_suppress_oneshot_sounds = mute || CL_Demo_Seeking();
	cl_demo_suppress_effects = CL_Demo_Seeking();
	want_pause = cls.demopaused || cl.paused || mute;
	// while paused, re-apply every frame: looping sounds started after the
	// pause (for example by entities coming into view) would otherwise play
	if (want_pause || want_pause != demoplay.sound_paused)
	{
		S_PauseGameSounds(want_pause);
		if (want_pause != demoplay.sound_paused)
			Con_DPrintf("demo: game sounds %s\n", want_pause ? "paused" : "resumed");
		demoplay.sound_paused = want_pause;
	}
}

static void CL_Demo_SpeedStep(int dir)
{
	int i, n = (int)(sizeof(cl_demo_speed_ladder) / sizeof(cl_demo_speed_ladder[0]));
	float cur = cl_demo_speed.value, next = cur;

	if (dir > 0)
	{
		for (i = 0; i < n; i++)
			if (cl_demo_speed_ladder[i] > cur)
			{
				next = cl_demo_speed_ladder[i];
				break;
			}
	}
	else
	{
		for (i = n - 1; i >= 0; i--)
			if (cl_demo_speed_ladder[i] < cur)
			{
				next = cl_demo_speed_ladder[i];
				break;
			}
	}
	if (next != cur)
		Cvar_SetValueQuick(&cl_demo_speed, next);
	Con_Printf("Demo speed %g\n", cl_demo_speed.value);
}

static void CL_Demo_SpeedUp_f(cmd_state_t *cmd)
{
	CL_Demo_SpeedStep(1);
}

static void CL_Demo_SpeedDown_f(cmd_state_t *cmd)
{
	CL_Demo_SpeedStep(-1);
}

/*
==============================================================================
Prescan
==============================================================================
*/

/// reads the header of the record at pos and up to bufsize payload bytes
/// after the 16 byte header into buf. Returns the payload length (bit 31
/// stripped), or -1 on a short read. *side gets bit 31 (client to server).
static int CL_Demo_PeekRecord(qfile_t *f, fs_offset_t pos, qbool *side, unsigned char *buf, int bufsize, int *got)
{
	unsigned char head[4];
	unsigned int raw;
	int len, n;

	if (FS_Seek(f, pos, SEEK_SET) || FS_Read(f, head, 4) != 4)
		return -1;
	raw = Demo_U32(head);
	*side = (raw & 0x80000000u) != 0;
	len = (int)(raw & 0x7fffffffu);
	*got = 0;
	if (bufsize > 0)
	{
		n = min(len, bufsize);
		if (FS_Seek(f, 12, SEEK_CUR) || FS_Read(f, buf, n) != n)
			return -1;
		*got = n;
	}
	return len;
}

/// forward pass over the record headers: finds the time range from the
/// svc_time at the start of each server message
static void CL_Demo_Prescan(qfile_t *f)
{
	fs_offset_t pos = demoplay.data_start, size = demoplay.file_size;
	unsigned char peek[5];
	qbool side, first = true, monotonic = true;
	float first_t = 0, last = 0, t;
	int len, got;

	demoplay.file_end = pos;
	for (;;)
	{
		if (pos + 16 > size)
			break;
		len = CL_Demo_PeekRecord(f, pos, &side, NULL, 0, &got);
		if (len < 0)
			break;
		if (!side && (len < 1 || len > DEMO_MAX_SVC))
			break;
		if (pos + 16 + len > size)
			break; // truncated record
		if (!side)
		{
			got = min(len, (int)sizeof(peek));
			if (FS_Seek(f, 12, SEEK_CUR) || FS_Read(f, peek, got) != got)
				break;
			if (got >= 5 && peek[0] == svc_time)
			{
				t = Demo_F32(peek + 1);
				if (first)
				{
					first_t = t;
					first = false;
				}
				else if (t < last - 1.0f)
					monotonic = false; // demo across a map change
				last = t;
			}
		}
		pos += 16 + len;
		demoplay.file_end = pos;
	}

	if (!first)
	{
		demoplay.start_time = first_t;
		demoplay.start_known = true;
	}
	demoplay.end_time = first ? 0 : last;
	demoplay.times_valid = monotonic && !first && demoplay.end_time >= demoplay.start_time;
}

/*
==============================================================================
Open and close
==============================================================================
*/

void CL_Demo_Play_Open(qfile_t *f, fs_offset_t data_start)
{
	mempool_t *pool = demoplay.pool;
	char lenbuf[32];

	CL_Demo_Play_Close();
	memset(&demoplay, 0, sizeof(demoplay));
	demoplay.pool = pool;
	demoplay.open = true;
	demoplay.data_start = data_start;
	demoplay.file_size = FS_FileSize(f);
	demoplay.file_end = demoplay.file_size;

	// a new playdemo always starts at 1x
	Cvar_SetQuick(&cl_demo_speed, "1");

	if (cl_demo_prescan.integer)
	{
		CL_Demo_Prescan(f);
		FS_Seek(f, data_start, SEEK_SET);
	}

	dpsnprintf(lenbuf, sizeof(lenbuf), "%.3f", demoplay.times_valid ? demoplay.end_time - demoplay.start_time : 0.0f);
	Cvar_SetQuick(&cl_demo_length, lenbuf);
}

void CL_Demo_Play_Close(void)
{
	mempool_t *pool;

	if (!demoplay.open)
		return;
	if (demoplay.sound_paused)
	{
		S_PauseGameSounds(false);
		Con_DPrintf("demo: game sounds resumed\n");
	}
	if (demoplay.pool)
		Mem_EmptyPool(demoplay.pool);
	pool = demoplay.pool;
	memset(&demoplay, 0, sizeof(demoplay));
	demoplay.pool = pool;
	cl_demo_suppress_oneshot_sounds = false;
	cl_demo_suppress_effects = false;
	Cvar_SetQuick(&cl_demo_paused, "0");
	Cvar_SetQuick(&cl_demo_time, "0");
	Cvar_SetQuick(&cl_demo_length, "0");
	Cvar_SetQuick(&cl_demo_seeking, "0");
	Cvar_SetQuick(&cl_demo_seektarget, "0");
}

qbool CL_Demo_Seeking(void)
{
	return demoplay.seekstate != DEMOSEEK_NONE;
}

qbool CL_Demo_AtEnd(void)
{
	return demoplay.at_end;
}

/*
==============================================================================
State for menus, HUDs and tests
==============================================================================
*/

static float CL_Demo_CurrentTime(void)
{
	double t;
	if (demoplay.seek_pending && !demoplay.seek_pending_abs)
		return (float)demoplay.seek_pending_value; // the timeline shows the target while seeking
	if (CL_Demo_Seeking() && demoplay.start_known)
		return (float)max(0, demoplay.seek_target - demoplay.start_time);
	if (!demoplay.start_known || cls.signon != SIGNONS)
		return 0;
	t = bound(cl.mtime[1], cl.time, cl.mtime[0]) - demoplay.start_time;
	return (float)max(t, 0);
}

static void CL_Demo_UpdateCvars(void)
{
	char buf[32];
	int i;
	double start = demoplay.start_known ? demoplay.start_time : 0;

	CL_Demo_SetPausedCvar();
	i = demoplay.seekstate == DEMOSEEK_FF ? 2 : (demoplay.seek_pending || demoplay.seekstate != DEMOSEEK_NONE) ? 1 : 0;
	if (i != demoplay.cv_seeking)
	{
		demoplay.cv_seeking = i;
		Cvar_SetValueQuick(&cl_demo_seeking, i);
	}
	dpsnprintf(buf, sizeof(buf), "%.3f", !i ? 0.0
		: demoplay.seek_pending ? (demoplay.seek_pending_abs ? demoplay.seek_pending_value - start : demoplay.seek_pending_value)
		: demoplay.seek_target - start);
	if (strcmp(buf, demoplay.cv_seektarget))
	{
		dp_strlcpy(demoplay.cv_seektarget, buf, sizeof(demoplay.cv_seektarget));
		Cvar_SetQuick(&cl_demo_seektarget, buf);
	}
	dpsnprintf(buf, sizeof(buf), "%.3f", CL_Demo_CurrentTime());
	if (strcmp(buf, demoplay.cv_time))
	{
		dp_strlcpy(demoplay.cv_time, buf, sizeof(demoplay.cv_time));
		Cvar_SetQuick(&cl_demo_time, buf);
	}
}

static void CL_Demo_PrintInfoLine(void)
{
	Con_Printf("MVINFO time=%.3f length=%.3f speed=%g paused=%d seeking=%d viewent=%d health=%d\n",
		cls.demoplayback ? CL_Demo_CurrentTime() : 0.0f,
		(cls.demoplayback && demoplay.times_valid) ? demoplay.end_time - demoplay.start_time : 0.0f,
		cl_demo_speed.value,
		(cls.demoplayback && cls.demopaused) ? 1 : 0,
		demoplay.cv_seeking,
		cls.demoplayback ? cl.viewentity : 0,
		cls.demoplayback ? cl.stats[STAT_HEALTH] : 0);
}

static void CL_Demo_Info_f(cmd_state_t *cmd)
{
	if (Cmd_Argc(cmd) >= 2 && !strcmp(Cmd_Argv(cmd, 1), "sound"))
	{
		// test hook: game sound channels and dropped one-shot sounds
		int active, looping, paused;
		S_GameChannelStats(&active, &looping, &paused);
		Con_Printf("MVSOUND active=%d looping=%d paused=%d dropped=%u suppress=%d gamepaused=%d\n", active, looping, paused,
			cl_demo_dropped_sounds, cl_demo_suppress_oneshot_sounds ? 1 : 0, demoplay.sound_paused ? 1 : 0);
		return;
	}

	CL_Demo_PrintInfoLine();
	if (!cls.demoplayback)
	{
		Con_Printf("not playing a demo\n");
		return;
	}
	Con_Printf("demo %s: data %lld..%lld of %lld bytes, time %.3f of %.3f%s%s\n", cls.demoname,
		(long long)demoplay.data_start, (long long)demoplay.file_end, (long long)demoplay.file_size,
		CL_Demo_CurrentTime(), demoplay.times_valid ? demoplay.end_time - demoplay.start_time : 0.0f,
		demoplay.times_valid ? "" : " (length unknown)", demoplay.at_end ? " (at end)" : "");
	Con_Printf("pace: mtime0 %.6f mtime1 %.6f time %.6f start %.6f\n", cl.mtime[0], cl.mtime[1], cl.time, demoplay.start_known ? demoplay.start_time : 0.0);
	Con_Printf("seek: state %d target %.3f seeks %d restarts %d aborts %d restart ms last %.1f max %.1f mean %.1f ff slices %d ms max %.2f mean %.2f record ms max %.2f\n",
		(int)demoplay.seekstate, demoplay.seekstate != DEMOSEEK_NONE ? Demo_RelTime(demoplay.seek_target) : 0.0f,
		demoplay.seek_count, demoplay.restart_count, demoplay.aborts, demoplay.restart_ms_last, demoplay.restart_ms_max,
		demoplay.restart_count ? demoplay.restart_ms_sum / demoplay.restart_count : 0.0, demoplay.ff_slices, demoplay.ff_slice_ms_max,
		demoplay.ff_slices ? demoplay.ff_slice_ms_sum / demoplay.ff_slices : 0.0, demoplay.max_record_ms);
}

void CL_Demo_Frame(void)
{
	if (!cls.demoplayback)
		return;
	CL_Demo_UpdateCvars();
	CL_Demo_UpdateSoundState();
	if (cl_demo_info_interval.value > 0 && host.realtime >= demoplay.info_next)
	{
		demoplay.info_next = host.realtime + cl_demo_info_interval.value;
		CL_Demo_PrintInfoLine();
	}
}

/*
==============================================================================
Seek

A forward seek reads ahead without pacing. A backward seek restarts the demo
from its first record and fast-forwards to the target. Meanwhile one-shot
sounds, particles, decals, light flashes and prints are suppressed.
==============================================================================
*/

qbool CL_Demo_SeekWaiting(void)
{
	return demoplay.seekstate == DEMOSEEK_PENDING;
}

void CL_Demo_NoteCSProgs(const unsigned char *data, fs_offset_t size)
{
	if (!cls.demoplayback || !demoplay.open || !data || size <= 0)
		return;
	if (demoplay.csprogs)
		Mem_Free(demoplay.csprogs);
	demoplay.csprogs = (unsigned char *)Mem_Alloc(demoplay.pool, size);
	memcpy(demoplay.csprogs, data, size);
	demoplay.csprogs_size = size;
}

void CL_Demo_OnServerinfo(void)
{
	if (!cls.demoplayback || CL_Demo_Seeking())
		return; // the start of the file is being reloaded
	if (!demoplay.seen_serverinfo)
	{
		demoplay.seen_serverinfo = true;
		return;
	}
	// demo across a map change: the times are not monotonic, only forward skips
	demoplay.times_valid = false;
	Cvar_SetQuick(&cl_demo_length, "0");
}

/// rewinds to the first record; the fast-forward replays the demo from there
static void CL_Demo_SeekRestart(void)
{
	S_StopAllSounds(); // CL_ClearState does it too; a failed restart stays silent
	// CL_VM_Init takes (and frees) cls.caughtcsprogsdata: give it a new copy
	if (demoplay.csprogs && !cls.caughtcsprogsdata)
	{
		cls.caughtcsprogsdata = (unsigned char *)Mem_Alloc(cls.permanentmempool, demoplay.csprogs_size);
		memcpy(cls.caughtcsprogsdata, demoplay.csprogs, demoplay.csprogs_size);
		cls.caughtcsprogsdatasize = demoplay.csprogs_size;
	}
	cls.signon = 0; // the svc_signonnum messages count up again
	demoplay.at_end = false;
	if (demoplay.autopaused_at_end)
	{
		cls.demopaused = false;
		demoplay.autopaused_at_end = false;
	}
	FS_Seek(cls.demofile, demoplay.data_start, SEEK_SET);
	demoplay.seekstate = DEMOSEEK_FF;
	demoplay.slice_start = demoplay.restart_begin = Sys_DirtyTime();
	demoplay.slice_restart = true;
	Con_DPrintf("demo_seek: restarting from the start for %.3f\n", Demo_RelTime(demoplay.seek_target));
	CL_Demo_UpdateSoundState();
	CL_Demo_UpdateCvars();
}

void CL_Demo_SeekAbort(const char *reason)
{
	Con_Printf("demo_seek failed: %s\n", reason);
	demoplay.aborts++;
	demoplay.seekstate = DEMOSEEK_NONE;
	demoplay.seek_pending = false;
	CL_Disconnect();
}

void CL_Demo_SeekPlan(void)
{
	double rel, target;

	if (!cls.demoplayback)
		return;
	demoplay.slice_start = Sys_DirtyTime(); // every frame, also when nothing is pending
	demoplay.slice_restart = false;
	if (demoplay.seekstate == DEMOSEEK_PENDING)
	{
		// the frame showing "seeking" was drawn, now do the work
		if (demoplay.pending_frames++ >= 1)
			CL_Demo_SeekRestart();
		return;
	}
	if (!demoplay.seek_pending)
		return;
	if (cls.signon != SIGNONS && demoplay.seekstate == DEMOSEEK_NONE)
		return; // still loading the demo
	demoplay.seek_pending = false;
	if (demoplay.seek_pending_abs)
		target = demoplay.seek_pending_value;
	else
	{
		rel = max(0, demoplay.seek_pending_value);
		if (demoplay.times_valid)
			rel = min(rel, max(0, (double)demoplay.end_time - demoplay.start_time - 0.001));
		target = demoplay.start_time + rel;
	}
	demoplay.seek_target = target;
	if (demoplay.seekstate == DEMOSEEK_NONE)
		demoplay.seek_begin = Sys_DirtyTime();
	demoplay.seek_count++;
	if (target >= cl.mtime[0])
	{
		// forward: read ahead without pacing
		demoplay.seekstate = DEMOSEEK_FF;
		if (demoplay.at_end)
		{
			demoplay.at_end = false;
			if (demoplay.autopaused_at_end)
			{
				cls.demopaused = false;
				demoplay.autopaused_at_end = false;
			}
		}
		CL_Demo_UpdateSoundState();
		CL_Demo_UpdateCvars();
		return;
	}
	// backward: restart from the start next frame
	demoplay.seekstate = DEMOSEEK_PENDING;
	demoplay.pending_frames = 0;
	CL_Demo_UpdateCvars(); // cl_demo_seeking 1 is visible before CSQC is shut down
}

static void CL_Demo_SeekSliceDone(double now)
{
	double ms = (now - demoplay.slice_start) * 1000.0;
	if (demoplay.slice_restart)
		return; // the frame of a restart ignores the budget
	demoplay.ff_slices++;
	demoplay.ff_slice_ms_sum += ms;
	demoplay.ff_slice_ms_max = max(demoplay.ff_slice_ms_max, ms);
}

qbool CL_Demo_SeekStep(void)
{
	double now;
	qbool readone;

	now = Sys_DirtyTime();
	readone = demoplay.last_step > demoplay.slice_start; // a record was read in this frame's slice
	if (readone)
		demoplay.max_record_ms = max(demoplay.max_record_ms, (now - demoplay.last_step) * 1000.0);
	demoplay.last_step = now;
	if (cl.mtime[0] >= demoplay.seek_target)
	{
		CL_Demo_SeekSliceDone(now);
		CL_Demo_SeekFinish();
		return true;
	}
	// at least one record per frame, whatever the budget (<= 0 would never read one)
	if (readone && now - demoplay.slice_start > cl_demo_seekbudget.value)
	{
		CL_Demo_SeekSliceDone(now);
		return true; // continue next frame
	}
	return false; // read one more record
}

static void CL_Demo_SeekFinish(void)
{
	int i;
	entity_t *e;

	// CL_LerpPoint returns 1 until the next tick
	cl.mtime[1] = cl.mtime[0];
	cl.oldtime = cl.time = cl.mtime[0];
	for (i = 0; i < cl.num_entities; i++)
	{
		e = &cl.entities[i];
		e->persistent.lerpdeltatime = 0;
		e->persistent.trail_allowed = false;
		VectorCopy(e->state_current.origin, e->persistent.oldorigin);
		VectorCopy(e->state_current.origin, e->persistent.neworigin);
		VectorCopy(e->state_current.angles, e->persistent.oldangles);
		VectorCopy(e->state_current.angles, e->persistent.newangles);
	}
	cl.num_particles = cl.free_particle = 0;
	if (cl.dlights)
		memset(cl.dlights, 0, sizeof(dlight_t) * cl.max_dlights);
	cl.num_dlights = 0;
	if (cl.effects)
		memset(cl.effects, 0, sizeof(cl_effect_t) * cl.max_effects);
	cl.num_effects = 0;
	if (cl.beams)
		memset(cl.beams, 0, sizeof(beam_t) * cl.max_beams);
	cl.num_beams = 0;
	cl.csqc_printtextbuf_len = 0;
	cl.csqc_printtextbuf[0] = 0;
	demoplay.seekstate = DEMOSEEK_NONE;
	if (demoplay.restart_begin > 0)
	{
		double ms = (Sys_DirtyTime() - demoplay.restart_begin) * 1000.0;
		demoplay.restart_count++;
		demoplay.restart_ms_last = ms;
		demoplay.restart_ms_sum += ms;
		demoplay.restart_ms_max = max(demoplay.restart_ms_max, ms);
		demoplay.restart_begin = 0;
	}
	Con_DPrintf("demo_seek: reached %.3f in %.1f ms\n", Demo_RelTime(cl.mtime[0]), (Sys_DirtyTime() - demoplay.seek_begin) * 1000.0);
	CL_Demo_UpdateSoundState();
	CL_Demo_UpdateCvars();
	// a seek requested meanwhile stays pending for the next CL_Demo_SeekPlan
}

/// "123.5", "2:03.5" or "1:02:03.5"; returns false on garbage
static qbool Demo_ParseTime(const char *str, double *out)
{
	double v = 0, part;
	char *end;
	int fields = 0;
	const char *p = str;

	for (;;)
	{
		if (!(*p >= '0' && *p <= '9') && *p != '.')
			return false;
		part = strtod(p, &end);
		if (end == p || part < 0)
			return false;
		v = v * 60 + part;
		fields++;
		p = end;
		if (*p == ':' && fields < 3)
		{
			p++;
			continue;
		}
		break;
	}
	if (*p || v != v || v > 1e7)
		return false;
	*out = v;
	return true;
}

static void CL_Demo_SeekCommand(const char *arg)
{
	double v, base;
	int sign = 0;

	if (!cls.demoplayback)
	{
		Con_Printf("not playing a demo\n");
		return;
	}
	if (cls.timedemo)
	{
		Con_Printf("demo_seek: not available in timedemo\n");
		return;
	}
	if (*arg == '+' || *arg == '-')
	{
		sign = *arg == '+' ? 1 : -1;
		arg++;
	}
	if (!Demo_ParseTime(arg, &v))
	{
		Con_Printf("demo_seek: bad time \"%s\" (seconds, m:ss or h:mm:ss, + or - for relative)\n", arg);
		return;
	}
	if (!demoplay.times_valid)
	{
		// unknown time range: only forward skips, counted from the current position
		if (sign <= 0 || v <= 0)
		{
			Con_Printf("demo_seek: the length of this demo is unknown, only forward skips work\n");
			return;
		}
		base = (demoplay.seek_pending && demoplay.seek_pending_abs) ? demoplay.seek_pending_value
			: (demoplay.seekstate != DEMOSEEK_NONE) ? demoplay.seek_target : cl.mtime[0];
		demoplay.seek_pending_abs = true;
		demoplay.seek_pending_value = base + v;
	}
	else
	{
		if (sign)
		{
			base = demoplay.seek_pending ? demoplay.seek_pending_value
				: (demoplay.seekstate != DEMOSEEK_NONE) ? demoplay.seek_target - demoplay.start_time : CL_Demo_CurrentTime();
			v = base + sign * v;
		}
		demoplay.seek_pending_abs = false;
		demoplay.seek_pending_value = bound(0, v, max(0, (double)demoplay.end_time - demoplay.start_time - 0.001));
	}
	demoplay.seek_pending = true;
	CL_Demo_UpdateCvars(); // cl_demo_seeking 1 right away
}

static void CL_Demo_Seek_f(cmd_state_t *cmd)
{
	if (Cmd_Argc(cmd) != 2)
	{
		Con_Printf("usage: demo_seek <time>   (seconds, m:ss or h:mm:ss from the start; +t or -t relative)\n");
		return;
	}
	CL_Demo_SeekCommand(Cmd_Argv(cmd, 1));
}

static void CL_Demo_Skip_f(cmd_state_t *cmd)
{
	char buf[64];
	const char *a;
	if (Cmd_Argc(cmd) > 2)
	{
		Con_Printf("usage: demo_skip [seconds]   (default cl_demo_skipstep; negative skips back)\n");
		return;
	}
	if (Cmd_Argc(cmd) == 2)
		a = Cmd_Argv(cmd, 1);
	else
	{
		dpsnprintf(buf, sizeof(buf), "%g", cl_demo_skipstep.value);
		a = buf;
	}
	if (*a == '-' || *a == '+')
		CL_Demo_SeekCommand(a);
	else
	{
		dpsnprintf(buf, sizeof(buf), "+%s", a);
		CL_Demo_SeekCommand(buf);
	}
}

/// FNV-1a, for demo_statehash
static unsigned int Demo_Hash(unsigned int h, const void *data, size_t size)
{
	const unsigned char *p = (const unsigned char *)data;
	while (size--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

static unsigned int Demo_HashInt(unsigned int h, int v)
{
	unsigned char b[4];
	b[0] = v & 0xFF; b[1] = (v >> 8) & 0xFF; b[2] = (v >> 16) & 0xFF; b[3] = (v >> 24) & 0xFF;
	return Demo_Hash(h, b, 4);
}

static int Demo_Eighths(float v)
{
	return (int)floor(v * 8.0f + 0.5f);
}

static void CL_Demo_StateHash_f(cmd_state_t *cmd)
{
	unsigned int hstats, hscores = 2166136261u, hents = 2166136261u, hcsqc = 2166136261u, total;
	int i, j, nents = 0, ncsqc = 0;
	entity_state_t *s;

	if (!cls.demoplayback || cls.signon != SIGNONS)
	{
		Con_Printf("MVHASH none (not playing)\n");
		return;
	}
	hstats = Demo_Hash(2166136261u, cl.stats, sizeof(cl.stats));
	for (i = 0; cl.scores && i < cl.maxclients; i++)
	{
		hscores = Demo_Hash(hscores, cl.scores[i].name, strlen(cl.scores[i].name) + 1);
		hscores = Demo_HashInt(hscores, cl.scores[i].frags);
		hscores = Demo_HashInt(hscores, cl.scores[i].colors);
	}
	for (i = 1; i < cl.num_entities; i++)
	{
		s = &cl.entities[i].state_current;
		if (!s->active)
			continue;
		nents++;
		hents = Demo_HashInt(hents, s->number);
		hents = Demo_HashInt(hents, s->modelindex);
		for (j = 0; j < 3; j++)
			hents = Demo_HashInt(hents, Demo_Eighths(s->origin[j]));
	}
	for (i = 1; i < MAX_EDICTS; i++)
		if (cl.csqc_server2csqcentitynumber[i])
		{
			ncsqc++;
			hcsqc = Demo_HashInt(hcsqc, i);
		}
	total = Demo_HashInt(Demo_HashInt(Demo_HashInt(Demo_HashInt(2166136261u, hstats), hscores), hents), hcsqc);
	Con_Printf("MVHASH %08x mtime0=%.6f stats=%08x scores=%08x ents=%08x/%d csqc=%08x/%d\n", total, cl.mtime[0],
		hstats, hscores, hents, nents, hcsqc, ncsqc);
}

/*
==============================================================================
End of demo
==============================================================================
*/

qbool CL_Demo_End(fs_offset_t rewind_to)
{
	qbool canpause;

	if (!cls.demoplayback)
		return false;
	if (demoplay.seekstate == DEMOSEEK_PENDING)
		return true; // a restart is already planned
	if (CL_Demo_Seeking())
		CL_Demo_SeekFinish(); // target past the end
	// no demo loop: demonum is -1 after CL_NextDemo ran out, but a fresh client
	// has 0 (FS gamedir init) and playdemo never sets it; without a startdemos
	// list there is nothing to advance to
	canpause = cl_demo_endpause.integer && (cls.demonum == -1 || !cls.demos[0][0]) && !cls.timedemo
		&& !Sys_CheckParm("-demo") && !Sys_CheckParm("-capturedemo");
#ifdef CONFIG_VIDEO_CAPTURE
	// a video capture ends with the demo (CL_StopPlayback, cl_capturevideo_demo_stop),
	// a pause would keep writing the last frame
	if (cl_capturevideo.integer || cls.capturevideo.active)
		canpause = false;
#endif
	if (!canpause)
		return false; // caller does the normal CL_Disconnect / CL_NextDemo

	if (rewind_to >= 0)
		FS_Seek(cls.demofile, rewind_to, SEEK_SET);
	if (!demoplay.at_end)
		Con_Print("End of demo (paused). Use demo_seek or stopdemo.\n");
	demoplay.at_end = true;
	demoplay.autopaused_at_end = true;
	cls.demopaused = true;
	CL_Demo_UpdateSoundState();
	CL_Demo_SetPausedCvar();
	return true;
}

void CL_Demo_PauseChanged(void)
{
	if (!cls.demoplayback)
		return; // pausedemo while recording a live game keeps its old behaviour
	demoplay.autopaused_at_end = false;
	// unpausing at the end reads the end again, which pauses again
	if (!cls.demopaused)
		demoplay.at_end = false;
	CL_Demo_UpdateSoundState();
	CL_Demo_SetPausedCvar();
}

void CL_Demo_Play_Init(void)
{
	demoplay.pool = Mem_AllocPool("demo playback", 0, NULL);

	Cvar_RegisterVariable(&cl_demo_speed);
	Cvar_RegisterCallback(&cl_demo_speed, CL_Demo_Speed_c);
	Cvar_RegisterVariable(&cl_demo_speed_mute);
	Cvar_RegisterVariable(&cl_demo_endpause);
	Cvar_RegisterVariable(&cl_demo_prescan);
	Cvar_RegisterVariable(&cl_demo_info_interval);
	Cvar_RegisterVariable(&cl_demo_skipstep);
	Cvar_RegisterVariable(&cl_demo_seekbudget);
	Cvar_RegisterVariable(&cl_demo_seeking);
	Cvar_RegisterVariable(&cl_demo_seektarget);
	Cvar_RegisterVariable(&cl_demo_paused);
	Cvar_RegisterVariable(&cl_demo_time);
	Cvar_RegisterVariable(&cl_demo_length);

	Cmd_AddCommand(CF_CLIENT, "demo_speedup", CL_Demo_SpeedUp_f, "demo playback: next higher speed (0.125, 0.25, 0.5, 1, 2, 4, 8, 16)");
	Cmd_AddCommand(CF_CLIENT, "demo_speeddown", CL_Demo_SpeedDown_f, "demo playback: next lower speed (0.125, 0.25, 0.5, 1, 2, 4, 8, 16)");
	Cmd_AddCommand(CF_CLIENT, "demo_info", CL_Demo_Info_f, "print the demo playback state; the first line (MVINFO ...) is machine readable; \"demo_info sound\" prints the game sound channels");
	Cmd_AddCommand(CF_CLIENT, "demo_seek", CL_Demo_Seek_f, "demo playback: go to a time (seconds, m:ss or h:mm:ss from the start; +t or -t relative to the current time)");
	Cmd_AddCommand(CF_CLIENT, "demo_skip", CL_Demo_Skip_f, "demo playback: skip forward by the given seconds (default cl_demo_skipstep); negative skips back");
	Cmd_AddCommand(CF_CLIENT, "demo_statehash", CL_Demo_StateHash_f, "print a hash of the demo client state (stats, scores, entities); for tests");
}
