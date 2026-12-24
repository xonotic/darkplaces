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

// cl_mvdemo.h -- multiview (MVD1) demo playback: header, keyframes, side
// records and the point of view of the watched player. The generic demo
// playback (cl_demo_play.c) calls the hooks below; each does nothing unless
// a multiview demo is playing.

#ifndef CL_MVDEMO_H
#define CL_MVDEMO_H

#include "qtypes.h"
#include "qstats.h"
#include "fs.h"

struct cmd_state_s;

/// stats [0, MVD_POV_STAT_LIMIT) follow the watched player in multiview
/// playback, [MVD_POV_STAT_LIMIT, MAX_CL_STATS) (movevars) come from the base stream
#define MVD_POV_STAT_LIMIT MAX_VM_STAT

void  CL_MVDemo_Init(void);
/// CL_Demo_Play_Open, file at the first record: reads a multiview header and
/// the trailer index; sets *prescan for a multiview file
void  CL_MVDemo_Open(qfile_t *f, qbool *prescan);
/// CL_Demo_Play_Open, after the prescan: keyframe list and match cvars
void  CL_MVDemo_OpenDone(void);
/// CL_Demo_Prescan, for each complete record: builds the keyframe index;
/// false = the data ends here (trailer)
qbool CL_MVDemo_PrescanRecord(qfile_t *f, fs_offset_t pos, qbool side, int len);
/// CL_Demo_Play_Close; idempotent
void  CL_MVDemo_Close(void);
/// true while a multiview demo (valid MV header) is playing
qbool CL_MVDemo_Active(void);
/// multiview only: true if no complete record starts at recstart (truncated
/// tail, or the trailer index was reached)
qbool CL_MVDemo_PastEnd(fs_offset_t recstart);
/// a bit31 (client to server) record of length len starts at recstart and its
/// length field was read. Reads or skips it. Returns false if playback ended
/// or paused (the caller returns).
qbool CL_MVDemo_ReadSideRecord(unsigned int len, fs_offset_t recstart);
/// peek: the next record is a complete bit31 record before the end of data
qbool CL_MVDemo_NextIsSideRecord(void);

/// CL_LerpPlayer: view angles, punch, velocity of the watched player; true = handled
qbool CL_MVDemo_LerpPlayer(void);
/// CSQC_SetGlobals: interpolated origin and velocity of the watched player; false = not available
qbool CL_MVDemo_GetViewOrigin(vec3_t org, vec3_t vel);
/// svc_updatestat(ubyte): true if the value was stored by the multiview overlay
qbool CL_MVDemo_RedirectStat(int i, int value);
/// svc_clientdata of the base stream: save must hold MVD_POV_STAT_LIMIT ints
void  CL_MVDemo_BaseClientdataBegin(int *save);
void  CL_MVDemo_BaseClientdataEnd(const int *save);
/// svc_setview in multiview mode (the reader decides the view entity)
void  CL_MVDemo_OnSetview(int ent);
/// svcs allowed in a PRIV payload (cl_parse_restricted)
qbool CL_MVDemo_PrivAllowed(int cmd);
/// stufftext from a PRIV payload: false if any command in it is denied
qbool CL_MVDemo_PrivStuffAllowed(const char *text);
/// CL_Parse_ErrorCleanUp: a Host_Error inside a PRIV or KEY payload
void  CL_MVDemo_ParseErrorCleanUp(void);
/// legacy entity n for the watched player: 0 normal, 1 hidden, 2 exterior model only
int   CL_MVDemo_EntityVisibility(int n);

/// the parts of a keyframe are being read (a seek is running)
qbool CL_MVDemo_SeekInKey(void);
/// false after a map change inside a multiview demo
qbool CL_MVDemo_Seekable(void);
/// CL_Demo_SeekPlan: true = load a keyframe (backward or far forward seek)
qbool CL_MVDemo_SeekToKey(double target);
/// CL_Demo_SeekRestart: resets the match and sets *start to the keyframe;
/// false = not a multiview demo (restart from the start of the file)
qbool CL_MVDemo_SeekRestart(fs_offset_t *start);
/// CL_Demo_SeekAbort: true = retry with the previous keyframe
qbool CL_MVDemo_SeekRetry(void);
/// CL_Demo_SeekStep at the target time: false = read the side records first
qbool CL_MVDemo_SeekReady(void);
/// CL_Demo_SeekFinish: the watched player at the target
void  CL_MVDemo_SeekFinish(void);
/// a second svc_serverinfo during playback: true = handled (multiview demo)
qbool CL_MVDemo_OnMapChange(void);

/// CL_Demo_UpdateCvars: cl_demo_pov_active, cl_demo_pov_serial, cl_demo_mvslots
void  CL_MVDemo_UpdateCvars(void);
/// CL_Demo_Frame: before and after the cvar and sound updates
void  CL_MVDemo_FrameBegin(void);
void  CL_MVDemo_FrameEnd(void);
/// the multiview fields of the MVINFO line
const char *CL_MVDemo_InfoFields(void);
/// time of the last POV record parsed, 0 if none
float CL_MVDemo_LastPOVTime(void);
/// demo_info stats|owners|index; false = not one of those
qbool CL_MVDemo_InfoCommand(struct cmd_state_s *cmd);
/// demo_info of a multiview demo: header, index, view, seek and slot lines; false = not multiview
qbool CL_MVDemo_Info(void);
/// demo_statehash: folds the multiview slots into total, tail gets "slots=... pov=..."
unsigned int CL_MVDemo_StateHash(unsigned int total, char *tail, size_t tailsize);

#endif
