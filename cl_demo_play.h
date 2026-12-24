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
/// the seek cannot continue: stops it and disconnects
void  CL_Demo_SeekAbort(const char *reason);
/// CL_StopDownload caught the demo's embedded csprogs
void  CL_Demo_NoteCSProgs(const unsigned char *data, fs_offset_t size);
/// svc_serverinfo during demo playback
void  CL_Demo_OnServerinfo(void);

#endif
