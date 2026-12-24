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

// cl_demo_play.h -- demo playback controls: speed, pause and sound handling,
// seeking, the demo length and the end-of-demo pause. Works for any demo.

#ifndef CL_DEMO_PLAY_H
#define CL_DEMO_PLAY_H

#include "qtypes.h"
#include "fs.h"

struct cvar_s;

/// playback speed multiplier for demos (not timedemo), clamped to [0.01, 64]
extern struct cvar_s cl_demo_speed;

/// set while one-shot game sounds must not start (seeking, or fast playback)
extern qbool cl_demo_suppress_oneshot_sounds;
/// set while particles, decals, light flashes and prints are suppressed (seeking)
extern qbool cl_demo_suppress_effects;
/// one-shot sounds dropped by cl_demo_suppress_oneshot_sounds (test statistics)
extern unsigned int cl_demo_dropped_sounds;

void  CL_Demo_Play_Init(void);
/// called by CL_PlayDemo once the cd-track line was read; data_start = first record
void  CL_Demo_Play_Open(qfile_t *f, fs_offset_t data_start);
/// called by CL_StopPlayback before the file is closed; idempotent
void  CL_Demo_Play_Close(void);
/// true while the end-of-demo pause is active (the reader must stop)
qbool CL_Demo_AtEnd(void);
/// EOF, short read or svc_disconnect during demo playback.
/// rewind_to >= 0: file offset to rewind to when pausing, -1 = no rewind.
/// Returns true if the end was handled (demo paused), false if the caller
/// must continue with the normal end of demo (disconnect / next demo).
qbool CL_Demo_End(fs_offset_t rewind_to);
/// once per client frame, right after CL_ReadDemoMessage
void  CL_Demo_Frame(void);
/// pausedemo toggled cls.demopaused during playback
void  CL_Demo_PauseChanged(void);
/// recompute sound pause and one-shot suppression; no-op unless playing a demo
void  CL_Demo_UpdateSoundState(void);

/// true while a demo seek is restarting the demo or fast-forwarding
qbool CL_Demo_Seeking(void);
/// CL_ReadDemoMessage: top of every call; may restart the demo or start a fast-forward
void  CL_Demo_SeekPlan(void);
/// a restart starts next frame: nothing is read this frame
qbool CL_Demo_SeekWaiting(void);
/// fast-forward pacing: true = stop reading this frame (finished or budget used)
qbool CL_Demo_SeekStep(void);
/// the seek cannot continue: stops it and disconnects (multiview: retries
/// with the previous keyframe first)
void  CL_Demo_SeekAbort(const char *reason);
/// CL_StopDownload caught the demo's embedded csprogs
void  CL_Demo_NoteCSProgs(const unsigned char *data, fs_offset_t size);
/// svc_serverinfo during demo playback
void  CL_Demo_OnServerinfo(void);

/*
The playback state below is shared with cl_mvdemo.c, which reads the times
and the seek state and, for multiview demos, sets the times from the file
header and trailer. Nothing else should use it.
*/

typedef enum demo_seekstate_e
{
	DEMOSEEK_NONE,              // linear playback
	DEMOSEEK_PENDING,           // a restart (multiview: keyframe load) starts next frame ("seeking" is drawn first)
	DEMOSEEK_FF                 // unpaced fast-forward to the target
} demo_seekstate_t;

typedef struct cl_demoplay_s
{
	struct mempool_s *pool;

	// ---- per file: set by CL_Demo_Play_Open, cleared by CL_Demo_Play_Close ----
	qbool open;                 // a demo file is attached
	float start_time, end_time; // absolute svc times
	qbool start_known;          // start_time is valid
	qbool times_valid;          // start/end known and monotonic: cl_demo_length is meaningful
	fs_offset_t data_start;     // file offset just after the cd-track line (= first record); a restart seeks here
	fs_offset_t file_size;
	fs_offset_t file_end;       // end of the records the prescan accepted; multiview: end of the playable data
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

extern cl_demoplay_t demoplay;

/// reads the header of the record at pos and up to bufsize payload bytes
/// after the 16 byte header into buf. Returns the payload length (bit 31
/// stripped), or -1 on a short read. *side gets bit 31 (client to server).
int   CL_Demo_PeekRecord(qfile_t *f, fs_offset_t pos, qbool *side, unsigned char *buf, int bufsize, int *got);
/// publish the read-only cvars (cl_demo_time, cl_demo_seeking, ...) now
void  CL_Demo_UpdateCvars(void);

#endif
