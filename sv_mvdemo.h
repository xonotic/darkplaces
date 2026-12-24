// sv_mvdemo.h: server-side multiview demo recorder (MVD1 format, doc/mvdemo)

#ifndef SV_MVDEMO_H
#define SV_MVDEMO_H

#include "qtypes.h"

struct client_s;

/// the recorder pseudo client while recording, else NULL; every hook in the
/// live code paths is guarded by this pointer
extern struct client_s *sv_mvdemo_client;
/// recorder edict number R while recording, else 0
extern int sv_mvdemo_recorder_entnum;
/// effective omniscient mode of the running recording
extern qbool sv_mvdemo_omniscient_effective;
/// a start is pending or an auto-start is armed (checked at the top of SV_SendClientMessages)
extern qbool mvd_wants_start;

void SV_MVDemo_Init(void);

// lifecycle
void SV_MVDemo_SpawnServerBegin(void);  ///< stop now (no QC), clear pending start state
void SV_MVDemo_SpawnServerEnd(void);    ///< auto-start (or arm it) if sv_mvdemo
void SV_MVDemo_Shutdown(void);          ///< stop now (no QC, no ED_Free); safe after a Host_Error longjmp
qbool SV_MVDemo_Start(const char *matchid); ///< false (with a console message) on refusal
void SV_MVDemo_RequestStop(void);       ///< deferred stop

// per server frame (sv_send.c)
void SV_MVDemo_FrameBegin(void);        ///< top of SV_SendClientMessages: pending/auto start
void SV_MVDemo_CapturePOV(void);        ///< before the client loop consumes dmg_take/fixangle
void SV_MVDemo_Frame(void);             ///< after the real clients were sent

// identity
void SV_MVDemo_OnConnect(int slot);     ///< SV_ConnectClient, always (bumps the slot generation)

// broadcast tees (whole messages)
void SV_MVDemo_GlobalReliable(const unsigned char *data, int len);
void SV_MVDemo_GlobalUnreliable(const unsigned char *data, int len);

// private (per slot) tees
int SV_MVDemo_TeeMode(void);            ///< sv_mvdemo_tee while recording (0, 1 or 2), else 0
void SV_MVDemo_PrivAppend(int slot, const unsigned char *data, int len);
struct sizebuf_s *SV_MVDemo_PrivScratch(void); ///< emptied MSG_ONE target for tee mode 2

// messages addressed to the recorder entity R
struct sizebuf_s *SV_MVDemo_RecorderReliable(void); ///< QC MSG_ONE target when msg_entity == R
void SV_MVDemo_RecorderAppend(const unsigned char *data, int len); ///< complete message to R

/// SV_Download_f: true = refuse with *reason (a multiview demo still being recorded,
/// or a file name Win32 resolves to another file)
qbool SV_MVDemo_DownloadRefused(const char *path, const char **reason);

// QC builtins (DP_SV_MVDEMO)
struct prvm_prog_s;
void VM_SV_mvdemo_recorder(struct prvm_prog_s *prog);   ///< #644 entity() mvdemo_recorder
void VM_SV_mvdemo_command(struct prvm_prog_s *prog);    ///< #645 string(string cmd, string arg) mvdemo_command

#endif
