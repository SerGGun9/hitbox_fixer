#include <Windows.h>


#include "auto_offset/auto_offset.hpp"
#include "utils/memory.hpp"
#include "utils/win32exception.hpp"

#include "clientdll/clientdll.hpp"
#include "engine/engine.hpp"
#include <rehlds/common/triangleapi.h>
#include <CDynPatcher.h>
#include <utils/patch.hpp>
#include <gl/GL.h>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <CStudioModelRenderer.h>
#include <rehlds/engine/mathlib_e.h>
#include <utlbuffer.h>
#include <shared.h>
#include <lz4.h>


#include "dep/VGUI/VGUI_Frame.h"
#include "dep/VGUI/VGUI_Panel.h"
#include "dep/VGUI2/IPanel.h"
#include "dep/VGUI2/ISurface.h"
#include "dep/VGUI2/IEngineVGui.h"

std::unordered_map<std::string, std::unique_ptr<CDynPatcher>> patchers;
std::vector<std::unique_ptr<IPatch>> patches;



client_static_t* cls;

vgui::ISurface* g_pISurface = nullptr;

typedef void (*pfnEngineMessage)();
typedef void (*pfnSVC_Parse)(void);
typedef struct svc_func_s {
	unsigned char opcode;
	char* pszname;
	pfnSVC_Parse pfnParse;
} svc_func_t;
svc_func_t* cl_parsefuncs;

int(*VGUI2_GetConsoleFont)();
enum FontRenderFlag_t
{
	FONT_LEFT = 0,
	FONT_RIGHT = 1,
	FONT_CENTER = 2
};


static int (*MSG_ReadByte_)();
static int (*MSG_ReadLong_)();
static int (*MSG_ReadBuf_)(int iSize, void* pbuf);

int* MSG_ReadCount = nullptr;
CGameStudioModelRenderer* g_StudioRenderer = nullptr;

inline float DotProduct(const float* a, const float* b) { return (a[0] * b[0] + a[1] * b[1] + a[2] * b[2]); };

void VectorTransform(const float* in1, float in2[3][4], float* out)
{
	out[0] = DotProduct(in1, in2[0]) + in2[0][3];
	out[1] = DotProduct(in1, in2[1]) + in2[1][3];
	out[2] = DotProduct(in1, in2[2]) + in2[2][3];
}
struct extra_player_info
{
	player_anim_params_s client_anim_params;
	player_anim_params_s server_anim_params;
	size_t num_bones;
	float(bone_transform_client)[64][128][3][4];
	float(bone_transform)[128][3][4];
} extra_info[32];

// hbf_vis_log: what the client drew for a player on each frame and what the server computed for the same frame
// (its data comes back with the acknowledgement of that frame's command). hbf_vis.log gets the offset of the
// server's clock every 10 s and every frame around a spawn, a mismatch and a mark (hbf_mark_hitb, hbf_mark_desync,
// hbf_mark_sync);
// hbf_vis_log 2: every frame, and one line per event

// the upper body: the main sequence, its frame, the blend out of the previous sequence (0.2 s), the pitch blend and
// the spine controllers
struct vis_pose_s
{
	int sequence;
	float frame;
	int prevsequence;
	float blend; // weight of the previous sequence, 0: no blend
	unsigned char blending[2];
	unsigned char controller[4];
};

// hitbox groups compared per part: head, chest, stomach, arms, legs
const int vis_parts[8] = { -1, 0, 1, 2, 3, 3, 4, 4 };
const char* const vis_part_names[5] = { "head", "chest", "stomach", "arms", "legs" };

struct vis_frame_s
{
	int seq; // outgoing sequence of the frame's command, 0: no frame
	int packet; // newest server packet the client had
	double cltime;
	vec3_t origin; // where the gait saw the player (prevgaitorigin)
	float body_yaw;
	float gaityaw;
	float gaitframe;
	float yaw_speed; // baseline.fuser1: how fast the standing legs follow the body
	int sequence;
	int gaitsequence;
	int gait_frames; // frames in the gait sequence: the gait frame wraps there
	float msg_time; // the newest state: time of its packet
	float animtime;
	float ph_time[2]; // the two newest entries of the position history the engine interpolates on
	vis_pose_s pose; // the upper body as the client set up its bones
	bool server; // the server's data for this frame arrived
	double server_cltime;
	vec3_t server_origin;
	float server_gaityaw;
	float server_gaitframe;
	bool server_pose_valid; // the server sent its pose (hitbox_fix 2.0.4.5 and later)
	vis_pose_s server_pose;
	int server_gaitsequence;
	bool hitboxes_valid; // both bone sets were there
	float hitboxes[5]; // farthest corner of a hitbox from its place on the client, per part (vis_parts), units
};

// hbf_vis_log: the client's StudioProcessGait calls of a frame: how often the legs advanced and by which step
struct vis_gait_s
{
	int seq;
	int calls;
	float dt_ms; // m_clTime - m_clOldTime of the last call
	float gaitframe_before; // before the first call
};

struct vis_player_s
{
	vis_frame_s frames[64];
	int spawn_countdown; // frames left until the spawn is logged
	bool mismatch;
	int matching; // compared frames in a row that match, while a mismatch lasts
	double next_dump; // client time before which a mismatch is not logged again
	bool dead;
	vis_gait_s gait[64];
	studiohdr_t* client_header; // the model the client draws: its hitboxes on the client's bones
	studiohdr_t* server_header; // the entity's model: its hitboxes on the server's bones (as the red ones are drawn)
	int written; // hbf_vis_log 2: the newest frame written
	float history_written; // hbf_vis_log 2: the newest entry of the position history written
};

struct vis_clock_s
{
	int n[2]; // frames without / with a new server packet
	double sum[2];
	double sum_sq;
	double min, max;
	double next_report;
} vis_clock;

// hbf_vis_log: the client's clock (cl.time) moves by whole milliseconds against the sum of its frame lengths, except
// when it takes a packet's time (more than 0.1 s off it) or a correction is cut at 7.5 ms. Only then does its part of
// a millisecond change, and the server can know it only from such moments: each is written ("cr"), with the 1500
// frames after it ("ct"). Checked every frame (HUD_Frame) against two sums: of cl.time - cl.oldtime and of the
// frame time HUD_Frame gets, and in svc_time
struct vis_clock_part_s
{
	double steps; // cl.time - cl.oldtime of every frame, added up
	double frames; // HUD_Frame's frame time, added up
	double last_time;
	double part[2]; // part of a millisecond of cl.time - steps, cl.time - frames
	int trace_left;
	bool valid;
} vis_clock_part;

vis_player_s vis_players[32];
FILE* vis_log = nullptr;
cvar_t* hbf_vis_log = nullptr;

void VisWrite(const char* format, ...)
{
	if (!vis_log)
	{
		vis_log = fopen("hbf_vis.log", "a");

		if (!vis_log)
			return;
	}
	va_list args;
	va_start(args, format);
	vfprintf(vis_log, format, args);
	va_end(args);
}

float VisAngleDiff(float a, float b)
{
	float d = fmodf(a - b, 360.0f);

	if (d > 180.0f)
		d -= 360.0f;
	else if (d < -180.0f)
		d += 360.0f;

	return d;
}

// the frame of the main sequence at the client's time (CStudioModelRenderer::StudioEstimateFrame, as the module has it)
float VisEstimateFrame(const mstudioseqdesc_t* pseqdesc, float frame, float animtime, float framerate, double cltime)
{
	const int frames = pseqdesc->numframes;
	double f = frames > 1 ? frame * (frames - 1) / 256.0 : 0.0;

	if (cltime >= animtime)
		f += (cltime - animtime) * framerate * pseqdesc->fps;

	if (pseqdesc->flags & STUDIO_LOOPING)
	{
		if (frames > 1)
			f -= int(f / (frames - 1)) * (frames - 1);

		if (f < 0)
			f += frames - 1;
	}
	else
	{
		if (f >= frames - 1.001)
			f = frames - 1.001;

		if (f < 0)
			f = 0;
	}
	return float(f);
}

// weight of the previous sequence: the bones blend out of it for 0.2 s after the sequence changed
float VisSequenceBlend(float sequencetime, double cltime)
{
	return sequencetime && sequencetime + 0.2 > cltime ? float(1.0 - (cltime - sequencetime) / 0.2) : 0.0f;
}

vis_pose_s VisClientPose(const cl_entity_t* ent, studiohdr_t* header, double cltime)
{
	vis_pose_s pose{};
	pose.sequence = ent->curstate.sequence;
	pose.prevsequence = ent->latched.prevsequence;
	pose.blend = VisSequenceBlend(ent->latched.sequencetime, cltime);
	memcpy(pose.blending, ent->curstate.blending, sizeof(pose.blending));
	memcpy(pose.controller, ent->curstate.controller, sizeof(pose.controller));

	if (header && pose.sequence >= 0 && pose.sequence < header->numseq)
	{
		const auto pseqdesc = (mstudioseqdesc_t*)((byte*)header + header->seqindex) + pose.sequence;
		pose.frame = VisEstimateFrame(pseqdesc, ent->curstate.frame, ent->curstate.animtime, ent->curstate.framerate, cltime);
	}
	return pose;
}

// one frame: what the client drew and how its legs advanced (StudioProcessGait calls, the last step, the gait frame
// before them), the server's data for the same frame, and how far the server's hitboxes were from the client's
void VisWriteFrame(int player, int seq)
{
	const auto& p = vis_players[player];
	const auto& f = p.frames[seq & 63];
	const auto& g = p.gait[seq & 63];
	const bool gait = g.seq == seq;
	char server[400] = "";

	if (f.server)
	{
		int n = snprintf(server, sizeof(server), " | sv %+.2f ms pos %+.3f %+.3f %+.3f legs %.1f (%+.1f) gf %.2f",
			(f.cltime - f.server_cltime) * 1000.0, f.server_origin[0] - f.origin[0], f.server_origin[1] - f.origin[1],
			f.server_origin[2] - f.origin[2], f.server_gaityaw, VisAngleDiff(f.server_gaityaw, f.gaityaw), f.server_gaitframe);

		if (f.server_pose_valid)
		{
			const auto& sp = f.server_pose;
			n += snprintf(server + n, sizeof(server) - n, " svup %d f %.2f prev %d s %.2f bl %d %d ct %d %d %d %d gseq %d",
				sp.sequence, sp.frame, sp.prevsequence, sp.blend, sp.blending[0], sp.blending[1], sp.controller[0],
				sp.controller[1], sp.controller[2], sp.controller[3], f.server_gaitsequence);
		}
		if (f.hitboxes_valid)
		{
			snprintf(server + n, sizeof(server) - n, " | hb %.2f %.2f %.2f %.2f %.2f",
				f.hitboxes[0], f.hitboxes[1], f.hitboxes[2], f.hitboxes[3], f.hitboxes[4]);
		}
	}
	const auto& cp = f.pose;
	VisWrite("%d %.5f pkt %d | pos %.3f %.3f %.3f body %.1f legs %.1f gf %.2f turn %.2f seq %d/%d"
		" | msg %.4f anim %.4f ph %.4f %.4f | up %d f %.2f prev %d s %.2f bl %d %d ct %d %d %d %d"
		" | gait x%d dt %.2f from %.2f%s\n",
		seq, f.cltime, f.packet, f.origin[0], f.origin[1], f.origin[2], f.body_yaw, f.gaityaw, f.gaitframe,
		f.yaw_speed, f.sequence, f.gaitsequence, f.msg_time, f.animtime, f.ph_time[0], f.ph_time[1],
		cp.sequence, cp.frame, cp.prevsequence, cp.blend, cp.blending[0], cp.blending[1], cp.controller[0],
		cp.controller[1], cp.controller[2], cp.controller[3], gait ? g.calls : 0, gait ? g.dt_ms : 0.0f,
		gait ? g.gaitframe_before : 0.0f, server);
}

// an event. hbf_vis_log 1: with every frame of the player between its 48 last commands, the newest last, and the
// position history the engine interpolated them on; hbf_vis_log 2 writes those anyway, the line marks the moment
void VisDump(int player, const char* reason)
{
	const auto& p = vis_players[player];
	const int last = cls->netchan.outgoing_sequence;

	VisWrite("== %s, player %d, ex_interp %.3f, cl_updaterate %.0f\n", reason, player + 1,
		oEngine.pfnGetCvarFloat("ex_interp"), oEngine.pfnGetCvarFloat("cl_updaterate"));

	if (hbf_vis_log->value >= 2)
	{
		fflush(vis_log);
		return;
	}
	double window_start = 0;

	for (int seq = last - 47; seq <= last; seq++)
	{
		const auto& f = p.frames[seq & 63];

		if (f.seq != seq)
			continue;

		if (!window_start)
			window_start = f.cltime;

		VisWriteFrame(player, seq);
	}

	const auto ent = oEngine.GetEntityByIndex(player + 1);

	if (ent)
	{
		for (int i = ent->current_position - HISTORY_MASK; i <= ent->current_position; i++)
		{
			const auto& ph = ent->ph[i & HISTORY_MASK];

			if (ph.animtime && ph.animtime >= window_start - 0.15)
				VisWrite("ph %.5f pos %.3f %.3f %.3f yaw %.1f\n", ph.animtime, ph.origin[0], ph.origin[1], ph.origin[2], ph.angles[1]);
		}
	}
	fflush(vis_log);
}

// hbf_vis_log 2: the frames old enough for the server's data to have come back (16 commands), and the new entries of
// the position history
void VisWriteContinuous(int player, const cl_entity_t* ent)
{
	auto& p = vis_players[player];
	const int upto = cls->netchan.outgoing_sequence - 16;
	int seq = p.written + 1;

	if (!p.written)
	{
		char reason[32];
		snprintf(reason, sizeof(reason), "log start at %d", cls->netchan.outgoing_sequence);
		VisDump(player, reason);
	}
	if (seq > upto || upto - seq > 47)
		seq = upto - 47;

	for (; seq <= upto; seq++)
	{
		if (p.frames[seq & 63].seq == seq)
			VisWriteFrame(player, seq);
	}
	p.written = upto;

	// a new map starts the time again
	if (ent->ph[ent->current_position & HISTORY_MASK].animtime < p.history_written - 1.0f)
		p.history_written = 0;

	for (int i = ent->current_position - HISTORY_MASK; i <= ent->current_position; i++)
	{
		const auto& ph = ent->ph[i & HISTORY_MASK];

		if (ph.animtime > p.history_written)
		{
			VisWrite("ph %.5f pos %.3f %.3f %.3f yaw %.1f\n", ph.animtime, ph.origin[0], ph.origin[1], ph.origin[2], ph.angles[1]);
			p.history_written = ph.animtime;
		}
	}
}

// the client advanced the legs of a player (StudioProcessGait): counted per frame
void VisGaitProcessed(int player, float gaitframe_before, double dt)
{
	if (!hbf_vis_log || !hbf_vis_log->value || player < 0 || player >= 32)
		return;

	const int seq = cls->netchan.outgoing_sequence;
	auto& g = vis_players[player].gait[seq & 63];

	if (g.seq != seq)
	{
		g = {};
		g.seq = seq;
		g.gaitframe_before = gaitframe_before;
	}
	g.calls++;
	g.dt_ms = float(dt * 1000.0);
}

void VisRecordFrame(int player, cl_entity_t* ent, studiohdr_t* header, double cltime)
{
	// a corpse is drawn as its player too, from another entity
	if (!hbf_vis_log || !hbf_vis_log->value || player < 0 || player >= 32 || !ent->player || ent->index != player + 1)
		return;

	auto info = g_pStudio->PlayerInfo(player);

	if (!info)
		return;

	auto& p = vis_players[player];
	const int seq = cls->netchan.outgoing_sequence;
	auto& f = p.frames[seq & 63];

	f = {};
	f.seq = seq;
	f.packet = cls->netchan.incoming_sequence;
	f.cltime = cltime;
	VectorCopy(info->prevgaitorigin, f.origin);
	f.body_yaw = ent->angles[1];
	f.gaityaw = info->gaityaw;
	f.gaitframe = info->gaitframe;
	f.yaw_speed = ent->baseline.fuser1;
	f.sequence = ent->curstate.sequence;
	f.gaitsequence = ent->curstate.gaitsequence;

	if (header && f.gaitsequence >= 0 && f.gaitsequence < header->numseq)
		f.gait_frames = ((mstudioseqdesc_t*)((byte*)header + header->seqindex) + f.gaitsequence)->numframes;

	f.msg_time = ent->curstate.msg_time;
	f.animtime = ent->curstate.animtime;
	f.ph_time[0] = ent->ph[ent->current_position & HISTORY_MASK].animtime;
	f.ph_time[1] = ent->ph[(ent->current_position - 1) & HISTORY_MASK].animtime;
	f.pose = VisClientPose(ent, header, cltime);

	const auto server_model = g_pStudio->GetModelByIndex(ent->curstate.modelindex);
	p.client_header = header;
	p.server_header = server_model ? (studiohdr_t*)g_pStudio->Mod_Extradata(server_model) : nullptr;

	if (hbf_vis_log->value >= 2)
		VisWriteContinuous(player, ent);

	const bool dead = f.sequence > 100;

	if (p.dead && !dead)
		p.spawn_countdown = 40;

	p.dead = dead;

	if (p.spawn_countdown && !--p.spawn_countdown)
	{
		char reason[32];
		snprintf(reason, sizeof(reason), "spawn at %d", seq);
		VisDump(player, reason);
	}
}

// how far each part's hitboxes on the server's bones are from the same hitboxes on the client's bones of the frame:
// the farthest of the 8 corners. Bones the server did not send (players that did not fit) are left out
bool VisCompareHitboxes(int player, int seq, float (&parts)[5])
{
	const auto& p = vis_players[player];
	auto& e = extra_info[player];

	if (!p.client_header || !p.server_header || !e.num_bones)
		return false;

	const auto client_boxes = (mstudiobbox_t*)((byte*)p.client_header + p.client_header->hitboxindex);
	const auto server_boxes = (mstudiobbox_t*)((byte*)p.server_header + p.server_header->hitboxindex);
	const int count = min(p.client_header->numhitboxes, p.server_header->numhitboxes);
	bool compared = false;

	for (auto& part : parts)
		part = 0.0f;

	for (int i = 0; i < count; i++)
	{
		const auto& cb = client_boxes[i];
		const auto& sb = server_boxes[i];

		// hitbox 20 is the shield
		if (i == 20 || sb.group < 0 || sb.group >= 8 || vis_parts[sb.group] < 0 || sb.bone < 0 || size_t(sb.bone) >= e.num_bones ||
			cb.bone < 0 || cb.bone >= 128)
			continue;

		auto& server_bone = e.bone_transform[sb.bone];

		if (!server_bone[0][0] && !server_bone[0][1] && !server_bone[0][2])
			continue;

		float farthest = 0.0f;

		for (int j = 0; j < 8; j++)
		{
			vec3_t corner, client_point, server_point, delta;
			corner[0] = (j & 1) ? cb.bbmin[0] : cb.bbmax[0];
			corner[1] = (j & 2) ? cb.bbmin[1] : cb.bbmax[1];
			corner[2] = (j & 4) ? cb.bbmin[2] : cb.bbmax[2];
			VectorTransform(corner, e.bone_transform_client[seq & 63][cb.bone], client_point);
			corner[0] = (j & 1) ? sb.bbmin[0] : sb.bbmax[0];
			corner[1] = (j & 2) ? sb.bbmin[1] : sb.bbmax[1];
			corner[2] = (j & 4) ? sb.bbmin[2] : sb.bbmax[2];
			VectorTransform(corner, server_bone, server_point);
			VectorSubtract(server_point, client_point, delta);
			farthest = max(farthest, sqrtf(DotProduct(delta, delta)));
		}
		auto& part = parts[vis_parts[sb.group]];
		part = max(part, farthest);
		compared = true;
	}
	return compared;
}

// the server's data for the frame of the acknowledged command
void VisCompare(int player, const player_anim_params_s& server, int version)
{
	if (!hbf_vis_log || !hbf_vis_log->value || player >= 32)
		return;

	auto& p = vis_players[player];
	const int seq = cls->netchan.incoming_acknowledged;
	auto& f = p.frames[seq & 63];

	if (f.seq != seq)
		return;

	f.server = true;
	f.server_cltime = server.m_clTime;
	VectorCopy(server.m_prevgaitorigin, f.server_origin);
	f.server_gaityaw = server.gaityaw;
	f.server_gaitframe = server.gaitframe;
	f.server_pose_valid = version >= 2;

	if (f.server_pose_valid)
	{
		f.server_pose.sequence = server.sequence;
		f.server_pose.frame = float(server.f);
		f.server_pose.prevsequence = server.prevsequence;
		f.server_pose.blend = VisSequenceBlend(server.sequencetime, server.m_clTime);
		memcpy(f.server_pose.blending, server.blending, sizeof(f.server_pose.blending));
		memcpy(f.server_pose.controller, server.controller, sizeof(f.server_pose.controller));
		f.server_gaitsequence = server.gaitsequence;
	}
	f.hitboxes_valid = VisCompareHitboxes(player, seq, f.hitboxes);

	// the clock: how far the server put this frame from the client's time
	const auto& before = p.frames[(seq - 1) & 63];
	const int with_packet = before.seq == seq - 1 && before.packet != f.packet;
	const double offset = (f.cltime - f.server_cltime) * 1000.0;

	if (vis_clock.n[0] + vis_clock.n[1] == 0)
	{
		vis_clock.min = vis_clock.max = offset;

		if (!vis_clock.next_report)
			vis_clock.next_report = f.cltime + 10.0;
	}
	vis_clock.n[with_packet]++;
	vis_clock.sum[with_packet] += offset;
	vis_clock.sum_sq += offset * offset;
	vis_clock.min = min(vis_clock.min, offset);
	vis_clock.max = max(vis_clock.max, offset);

	if (f.cltime >= vis_clock.next_report)
	{
		const int n = vis_clock.n[0] + vis_clock.n[1];
		const double mean = (vis_clock.sum[0] + vis_clock.sum[1]) / n;
		const double sd = sqrt(max(0.0, vis_clock.sum_sq / n - mean * mean));

		VisWrite("[%.3f] clock: client - server %+.2f ms (sd %.2f, %+.2f..%+.2f) over %d frames"
			" | frames with a new packet %+.2f (%d), without %+.2f (%d) | ex_interp %.3f fps_max %.0f\n",
			f.cltime, mean, sd, vis_clock.min, vis_clock.max, n,
			vis_clock.n[1] ? vis_clock.sum[1] / vis_clock.n[1] : 0.0, vis_clock.n[1],
			vis_clock.n[0] ? vis_clock.sum[0] / vis_clock.n[0] : 0.0, vis_clock.n[0],
			oEngine.pfnGetCvarFloat("ex_interp"), oEngine.pfnGetCvarFloat("fps_max"));
		fflush(vis_log);

		const double next = f.cltime + 10.0;
		vis_clock = {};
		vis_clock.next_report = next;
	}

	// a mismatch is logged once, when it starts, with the frames that led to it
	const float legs = fabsf(VisAngleDiff(f.server_gaityaw, f.gaityaw));
	vec3_t delta;
	VectorSubtract(f.server_origin, f.origin, delta);
	const float moved = sqrtf(DotProduct(delta, delta));
	float gait = f.server_gaitframe - f.gaitframe;

	if (f.gait_frames > 0)
		gait -= f.gait_frames * floorf(gait / f.gait_frames + 0.5f);

	const float frames = fabsf(gait);
	int worst_part = 0;

	for (int i = 1; i < 5; i++)
	{
		if (f.hitboxes[i] > f.hitboxes[worst_part])
			worst_part = i;
	}
	const float hitbox = f.hitboxes_valid ? f.hitboxes[worst_part] : 0.0f;

	if (f.sequence > 100)
		return;

	if (legs > 3.0f || moved > 1.0f || frames > 3.0f || hitbox > 2.0f)
	{
		p.matching = 0;

		if (!p.mismatch && f.cltime >= p.next_dump)
		{
			char reason[160];
			snprintf(reason, sizeof(reason), "mismatch at %d: legs %+.1f, position %.2f, gait frame %+.2f, hitbox %s %.2f",
				seq, VisAngleDiff(f.server_gaityaw, f.gaityaw), moved, gait, vis_part_names[worst_part], hitbox);
			VisDump(player, reason);
			p.next_dump = f.cltime + 2.0;
		}
		p.mismatch = true;
	}
	else if (p.mismatch && legs < 1.0f && moved < 0.3f && frames < 1.5f && hitbox < 1.0f && ++p.matching >= 20)
	{
		VisWrite("[%.3f] player %d matches again\n", f.cltime, player + 1);
		p.mismatch = false;
	}
}

// hbf_mark_hitb / hbf_mark_desync / hbf_mark_sync: the frames before the key, labelled with what the user saw (the
// hitboxes apart, the animations went apart, they came back together), and hbf_mark with the same label to the server
// for hbf_gait.log
void VisMark(const char* label)
{
	char reason[48];
	snprintf(reason, sizeof(reason), "hbf_mark_%s at %d", label, cls->netchan.outgoing_sequence);

	for (int player = 0; player < 32; player++)
	{
		const auto& f = vis_players[player].frames[cls->netchan.outgoing_sequence & 63];
		const auto& before = vis_players[player].frames[(cls->netchan.outgoing_sequence - 1) & 63];

		if (f.seq == cls->netchan.outgoing_sequence || before.seq == cls->netchan.outgoing_sequence - 1)
			VisDump(player, reason);
	}

	char command[32];
	snprintf(command, sizeof(command), "hbf_mark %s", label);
	oEngine.pfnServerCmd(command);
}

void VisMarkHitboxes()
{
	VisMark("hitb");
}

void VisMarkDesync()
{
	VisMark("desync");
}

void VisMarkSync()
{
	VisMark("sync");
}

void DrawString(int x, int y, float r, float g, float b, float a, DWORD alignment, const char* msg, ...)
{

	va_list va_alist;
	char buf[1024];
	va_start(va_alist, msg);
	_vsnprintf(buf, sizeof(buf), msg, va_alist);
	va_end(va_alist);
	wchar_t wbuf[1024];
	MultiByteToWideChar(CP_UTF8, 0, buf, 256, wbuf, 256);

	auto font = VGUI2_GetConsoleFont();
	int width, height;
	g_pISurface->GetTextSize(font, wbuf, width, height);

	if (alignment & FONT_RIGHT)
		x -= width;
	if (alignment & FONT_CENTER)
		x -= width / 2;

	g_pISurface->DrawSetTextFont(font);
	g_pISurface->DrawSetTextColor(r * 255, g * 255, b * 255, a * 255);
	g_pISurface->DrawSetTextPos(x, y - height / 2);
	g_pISurface->DrawPrintText(wbuf, wcslen(wbuf));
	g_pISurface->DrawFlushText();
}

struct CStudioModelRendererHook :public CGameStudioModelRenderer
{
	inline static int(CGameStudioModelRenderer::* StudioDrawPlayer_Orig)(int flags, entity_state_t* pplayer) = nullptr;
	inline static void(CGameStudioModelRenderer::* StudioRenderFinal_Orig)() = nullptr;
	inline static void(CGameStudioModelRenderer::* StudioEstimateGai_Orig)(entity_state_t* pplayer) = nullptr;
	inline static void(CGameStudioModelRenderer::* StudioYawBlend_Orig)(entity_state_t* pplayer) = nullptr;
	inline static void(CGameStudioModelRenderer::* StudioProcessGait_Orig)(entity_state_t* pplayer) = nullptr;
	inline static model_t* m_pWhiteSprite = nullptr;
	inline static float m_hullcolor[8][3] =
	{
		{  1.0,  1.0,  1.0 }, // Shield  : White
		{  1.0,  0.5,  0.5 }, // Head    : Light red
		{  0.5,  1.0,  0.5 }, // Chest   : Light green
		{  1.0,  1.0,  0.5 }, // Stomach : Light yellow
		{  0.5,  0.5,  1.0 }, // Leftarm : Light blue
		{  1.0,  0.5,  1.0 }, // Rightarm: Pink
		{  0.5,  1.0,  1.0 }, // Leftleg : Aqua
		{  1.0,  1.0,  1.0 }, // Rightleg: White
	};
	inline static int m_boxpnt[6][4] =
	{
		{ 0, 4, 6, 2 },
		{ 0, 1, 5, 4 },
		{ 0, 2, 3, 1 },
		{ 7, 5, 1, 3 },
		{ 7, 3, 2, 6 },
		{ 7, 6, 4, 5 },
	};

	void StudioDrawHulls(float(*transform)[128][3][4], bool is_server = false)
	{
		if (!m_pWhiteSprite)
		{
			m_pWhiteSprite = g_pStudio->Mod_ForName("sprites/white.spr", TRUE);
		}
		int i, j;
		float lv;
		vec3_t tmp;
		vec3_t p[8];
		vec3_t pos;
		mstudiobbox_t* pbbox;
		if(!is_server) 
			pbbox = (mstudiobbox_t*)((char*)m_pStudioHeader + m_pStudioHeader->hitboxindex);
		else
		{
			auto model = g_pStudio->GetModelByIndex(m_pCurrentEntity->curstate.modelindex);

			if (model)
			{
				studiohdr_t* extra = (studiohdr_t*)g_pStudio->Mod_Extradata(model);
				if (extra)
				{
					pbbox = (mstudiobbox_t*)((char*)extra + extra->hitboxindex);
				}
			}
		}
		oEngine.pTriAPI->SpriteTexture(m_pWhiteSprite, 0);
		oEngine.pTriAPI->RenderMode(kRenderTransAlpha);
		for (i = 0; i < m_pStudioHeader->numhitboxes; i++)
		{
			// skip shield
			if (i == 20)
				continue;

			for (j = 0; j < 8; j++)
			{
				tmp[0] = (j & 1) ? pbbox[i].bbmin[0] : pbbox[i].bbmax[0];
				tmp[1] = (j & 2) ? pbbox[i].bbmin[1] : pbbox[i].bbmax[1];
				tmp[2] = (j & 4) ? pbbox[i].bbmin[2] : pbbox[i].bbmax[2];
				VectorTransform(tmp, (*transform)[pbbox[i].bone], p[j]);
			}

			j = (pbbox[i].group % 8);

			oEngine.pTriAPI->Begin(TRI_QUADS);
			if(is_server)
				oEngine.pTriAPI->Color4f(1, 0, 0, 0.5f);
			else
				oEngine.pTriAPI->Color4f(0, 1, 0, 0.5f);


			for (j = 0; j < ARRAYSIZE(m_boxpnt); j++)
			{
				tmp[0] = tmp[1] = tmp[2] = 0;
				tmp[j % 3] = (j < 3) ? 1.0 : -1.0;

				oEngine.pTriAPI->Vertex3fv(p[m_boxpnt[j][0]]);
				oEngine.pTriAPI->Vertex3fv(p[m_boxpnt[j][1]]);
				oEngine.pTriAPI->Vertex3fv(p[m_boxpnt[j][2]]);
				oEngine.pTriAPI->Vertex3fv(p[m_boxpnt[j][3]]);
			}

			oEngine.pTriAPI->End();
		}
	}

	float Length(const vec_t* v)
	{
		return sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	}
	void StudioYawBlend_Hook(entity_state_t* pplayer)
	{
		static auto test = 0;
		if (test < 50)
		{
			oEngine.Con_Printf("PRE %f %f %f %f %f\n", m_pCurrentEntity->angles[1], m_pPlayerInfo->gaityaw, m_pCurrentEntity->origin[0], m_pCurrentEntity->origin[1], m_pCurrentEntity->origin[2]);
		}
		(this->*StudioYawBlend_Orig)(pplayer);

		if (m_pCurrentEntity->curstate.sequence > 100)
		{
			test = 0;
		}
		if (++test < 50)
		{
			oEngine.Con_Printf("POS %f %f\n", m_pCurrentEntity->angles[1], m_pPlayerInfo->gaityaw);
		}
	}
	// counts how often the client advanced a player's legs in a frame and by which step (hbf_vis.log)
	void StudioProcessGait_Hook(entity_state_t* pplayer)
	{
		const float before = m_pPlayerInfo ? m_pPlayerInfo->gaitframe : 0.0f;
		(this->*StudioProcessGait_Orig)(pplayer);
		VisGaitProcessed(m_nPlayerIndex, before, m_clTime - m_clOldTime);
	}
	void StudioEstimateGait_Hook(entity_state_t* pplayer)
	{
		StudioEstimateGait_Test(pplayer);

	}
	void StudioEstimateGait_Test(entity_state_t* pplayer)
	{
		long double v2; // fst7
		player_info_t* m_pPlayerInfo; // eax
		cl_entity_t* m_pCurrentEntity; // edx
		long double x; // fst6
		long double v6; // fst7
		long double v7; // fst7
		cl_entity_t* v8; // edx
		bool v9; // al
		bool v10; // zf
		player_info_t* v11; // eax
		long double v12; // fst6
		long double v13; // fst3
		long double v14; // fst5
		long double v15; // fst3
		char v17; // c2
		long double v18; // fst6
		long double v19; // fst5
		long double v20; // fst7
		long double v21; // fst6
		player_info_t* v22; // edx
		long double gaityaw; // fst7
		long double v24; // fst6
		long double y; // fst7
		bool v26; // cc
		player_info_t* v27; // esi
		player_info_t* v28; // eax
		float flYawDiff; // [esp+1Ch] [ebp-50h]
		float v30; // [esp+20h] [ebp-4Ch]
		float v31; // [esp+20h] [ebp-4Ch]
		float v32; // [esp+44h] [ebp-28h]
		float v33; // [esp+44h] [ebp-28h]
		float flYaw; // [esp+4Ch] [ebp-20h]
		float flYawa; // [esp+4Ch] [ebp-20h]
		vec3_t est_velocity; // [esp+50h] [ebp-1Ch] BYREF

		flYaw = this->m_clTime - this->m_clOldTime;
		flYaw = 0.01;

		if (flYaw < 0.0)
			goto LABEL_28;
		if (flYaw <= 1.0)
		{
			if (flYaw == 0.0)
			{
			LABEL_28:
				this->m_flGaitMovement = 0.0;
				return;
			}
		}
		else
		{
			flYaw = 1.0;
		}  
		v2 = flYaw;
		m_pPlayerInfo = this->m_pPlayerInfo;

		if (this->m_fGaitEstimation)
		{
			m_pCurrentEntity = this->m_pCurrentEntity;
			x = m_pCurrentEntity->origin[0];
			est_velocity[0] = x - m_pPlayerInfo->prevgaitorigin[0];
			est_velocity[1] = m_pCurrentEntity->origin[1] - m_pPlayerInfo->prevgaitorigin[1];
			est_velocity[2] = m_pCurrentEntity->origin[2] - m_pPlayerInfo->prevgaitorigin[2];
			m_pPlayerInfo->prevgaitorigin[0] = x;
			this->m_pPlayerInfo->prevgaitorigin[1] = this->m_pCurrentEntity->origin[1];
			this->m_pPlayerInfo->prevgaitorigin[2] = this->m_pCurrentEntity->origin[2];
			v30 = v2;
			v6 = Length(&est_velocity[0]);
			this->m_flGaitMovement = v6;
			if (v30 <= 0.0)
			{
				v7 = v30;
			LABEL_7:
				v8 = this->m_pCurrentEntity;
				this->m_flGaitMovement = 0.0;
				est_velocity[0] = 0.0;
				est_velocity[1] = 0.0;
				v9 = v8->curstate.sequence > 100;
				goto LABEL_8;
			}
			v26 = v6 / v30 >= 5.0;
			v7 = v30;
			if (!v26)
				goto LABEL_7;
		}
		else
		{
			VectorCopy(pplayer->velocity, est_velocity);
			v31 = v2;
			v24 = Length(&est_velocity[0]) * v31;
			v7 = v31;
			this->m_flGaitMovement = v24;
		}
		v8 = this->m_pCurrentEntity;
		v9 = v8->curstate.sequence > 100;
		if (est_velocity[1] == 0.0)
		{
			if (est_velocity[0] == 0.0)
			{
			LABEL_8:
				v10 = !v9;
				v11 = this->m_pPlayerInfo;
				if (v10)
				{
					v12 = v8->angles[1] - v11->gaityaw;
					v32 = v12 / 360.0;
					v13 = v12 - (long double)(360 * (int)v32);
					if (v13 <= 180.0)
						v14 = v13;
					else
						v14 = v13 - 360.0;
					if (v14 < -180.0)
						v14 = v14 + 360.0;
					v15 = v12;
					v15 = fmod(v15, 360.0);
					v18 = v14;
					flYawa = v15;
					v19 = flYawa;
					if (flYawa >= -180.0)
					{
						if (v19 > 180.0)
							v19 = v19 - 360.0;
					}
					else
					{
						v19 = v19 + 360.0;
					}
					if (v19 > -5.0 && v19 < 5.0)
						this->m_pCurrentEntity->baseline.fuser1 = 0.050000001;
					if (v19 < -90.0 || v19 > 90.0)
						this->m_pCurrentEntity->baseline.fuser1 = 3.5;
					if (v7 >= 0.25)
						v20 = v7 * v18;
					else
						v20 = v18 * (v7 * this->m_pCurrentEntity->baseline.fuser1);
					flYawDiff = v20;
					v21 = 0.0;
					if ((long double)(int)abs((int)flYawDiff) >= 0.1)
						v21 = v20;
					this->m_pPlayerInfo->gaityaw = v21 + this->m_pPlayerInfo->gaityaw;
					v22 = this->m_pPlayerInfo;
					gaityaw = v22->gaityaw;
					v33 = gaityaw / 360.0;
					v22->gaityaw = gaityaw - (long double)(360 * (int)v33);
					goto LABEL_28;
				}
				goto LABEL_36;
			}
			y = est_velocity[1];
		}
		else
		{
			y = est_velocity[1];
		}
		if (v8->curstate.sequence > 100)
		{
			v11 = this->m_pPlayerInfo;
		LABEL_36:
			v11->gaityaw = v11->gaityaw + v8->angles[1] - v11->gaityaw;
			return;
		}
		v27 = this->m_pPlayerInfo;
		v27->gaityaw = atan2(y, est_velocity[0]) * 180.0 / 3.141592653589793;
		v28 = this->m_pPlayerInfo;
		if (v28->gaityaw > 180.0)
		{
			v28->gaityaw = 180.0;
			v28 = this->m_pPlayerInfo;
		}
		if (v28->gaityaw < -180.0)
			v28->gaityaw = -180.0;
	}

	void StudioRenderFinal_Hook()
	{

		(this->*StudioRenderFinal_Orig)();
		if (this->m_pPlayerInfo && this->m_pCurrentEntity != oEngine.GetLocalPlayer())
		{

			auto info = g_pStudio->PlayerInfo(m_nPlayerIndex);
      extra_info[m_nPlayerIndex].client_anim_params.gaitframe = info->gaitframe;
      extra_info[m_nPlayerIndex].client_anim_params.gaityaw = info->gaityaw;
			extra_info[m_nPlayerIndex].client_anim_params.m_prevgaitorigin[0] = info->prevgaitorigin[0];
			extra_info[m_nPlayerIndex].client_anim_params.m_prevgaitorigin[1] = info->prevgaitorigin[1];
			extra_info[m_nPlayerIndex].client_anim_params.m_prevgaitorigin[2] = info->prevgaitorigin[2];
			extra_info[m_nPlayerIndex].client_anim_params.m_flGaitMovement = m_flGaitMovement;
      extra_info[m_nPlayerIndex].client_anim_params.m_clTime = m_clTime;
      extra_info[m_nPlayerIndex].client_anim_params.m_clOldTime = m_clOldTime;
			extra_info[m_nPlayerIndex].client_anim_params.angles[0] = this->m_pCurrentEntity->curstate.angles[0];
			extra_info[m_nPlayerIndex].client_anim_params.angles[1] = this->m_pCurrentEntity->curstate.angles[1];
			extra_info[m_nPlayerIndex].client_anim_params.angles[2] = this->m_pCurrentEntity->curstate.angles[2];
			StudioDrawHulls(&(extra_info[m_nPlayerIndex].bone_transform_client[cls->netchan.incoming_acknowledged & 63]), false);
			StudioDrawHulls(&(extra_info[m_nPlayerIndex].bone_transform), true);
			memcpy(&extra_info[m_nPlayerIndex].bone_transform_client[cls->netchan.outgoing_sequence & 63], m_pbonetransform, sizeof(float[128][3][4]));
			VisRecordFrame(m_nPlayerIndex, m_pCurrentEntity, m_pStudioHeader, m_clTime);
		}
	}
};


typedef bool(*APPACTIVE)();
bool is_active_app()
{
	return true;
}
double VisMsPart(double seconds)
{
	const double ms = seconds * 1000.0;
	return ms - floor(ms);
}

void VisClockFrame(double frame_time)
{
	if (!hbf_vis_log || !hbf_vis_log->value || !g_pStudio || !cls)
		return;

	int framecount;
	double now, old;
	g_pStudio->GetTimes(&framecount, &now, &old);

	auto& c = vis_clock_part;
	c.steps += now - old;
	c.frames += frame_time;

	const double part[2] = { VisMsPart(now - c.steps), VisMsPart(now - c.frames) };
	bool changed = !c.valid || now < c.last_time;

	for (int i = 0; i < 2; i++)
	{
		double change = part[i] - c.part[i];
		change -= floor(change + 0.5);
		changed = changed || fabs(change) > 0.002;
	}
	if (changed)
	{
		VisWrite("cr %d in %d | cl.time %.6f was %.6f step %.4f ms frame %.4f ms | ms part %.4f %.4f -> %.4f %.4f\n",
			cls->netchan.outgoing_sequence, cls->netchan.incoming_sequence, now, c.last_time, (now - old) * 1000.0,
			frame_time * 1000.0, c.valid ? c.part[0] : -1.0, c.valid ? c.part[1] : -1.0, part[0], part[1]);
		c.trace_left = 1500;
	}
	if (c.trace_left > 0)
	{
		c.trace_left--;
		VisWrite("ct %d in %d t %.6f st %.4f fr %.4f ms %.4f %.4f\n", cls->netchan.outgoing_sequence,
			cls->netchan.incoming_sequence, now, (now - old) * 1000.0, frame_time * 1000.0, part[0], part[1]);
	}
	c.part[0] = part[0];
	c.part[1] = part[1];
	c.last_time = now;
	c.valid = true;
}

pfnEngineMessage Parse_Time_Orig = nullptr;

// svc_time: the client may take the packet's time here
void Parse_Time()
{
	int framecount;
	double before, after, old;
	g_pStudio->GetTimes(&framecount, &before, &old);
	Parse_Time_Orig();
	g_pStudio->GetTimes(&framecount, &after, &old);

	if (hbf_vis_log && hbf_vis_log->value && after != before)
	{
		VisWrite("cr %d in %d | svc_time: cl.time %.6f -> %.6f\n", cls->netchan.outgoing_sequence,
			cls->netchan.incoming_sequence, before, after);
	}
}

void Parse_Timescale()
{
	static char i_buffer[0xffff];
	static char o_buffer[0xffff];
	auto check = MSG_ReadByte_();
	if (check != 0xff)
		return;

	auto size = MSG_ReadLong_();
	MSG_ReadBuf_(size, i_buffer);
  size_t output_size = LZ4_decompress_safe((const char*)i_buffer, o_buffer, size, 0xffff);
  CUtlBuffer buf(o_buffer, output_size);
  size_t version = buf.GetChar();
  do 
  {
		uint8_t player = buf.GetUnsignedChar();
		if (player != 0xff)
		{
			extra_info[player].server_anim_params.unpack_params(buf, &extra_info[player].bone_transform, extra_info[player].num_bones, int(version));
			VisCompare(player, extra_info[player].server_anim_params, int(version));
		}
	} while (buf.TellGet() < output_size);
}


template<typename T, typename H, typename O>
void hook_vtable(T* someInstance, size_t id, H hook, O original)
{
	auto vtableCell = *reinterpret_cast<void***>(someInstance) + id;
	reinterpret_cast<void*&>(*original) = *vtableCell;
#ifdef _WIN32
	DWORD dwOldProtect;
	VirtualProtect(vtableCell, 4, PAGE_EXECUTE_READWRITE, &dwOldProtect);
#else
	auto page = reinterpret_cast<void**>(
		reinterpret_cast<uintptr_t>(vtableCell) & ~0xFFF);
	if (mprotect(page, 4096, PROT_READ | PROT_WRITE | PROT_EXEC)) {
		std::printf("%d: %s\n", errno, strerror(errno));
		exit(errno);
	}
#endif

	* vtableCell = reinterpret_cast<void*&>(hook);

#ifdef _WIN32
	VirtualProtect(vtableCell, 4, dwOldProtect, &dwOldProtect);
#else
	if (mprotect(page, 4096, PROT_READ | PROT_EXEC)) {
		std::printf("%d: %s\n", errno, strerror(errno));
		exit(errno);
	}
#endif
}

svc_func_t* EngineMsgByName(char* szMsgName)
{
	for (int i = 0; i < 61; i++) {
		if (!strcmp(cl_parsefuncs[i].pszname, szMsgName))
			return &cl_parsefuncs[i];
	}

	return nullptr;
}

pfnEngineMessage HookEngineMsg(char* szMsgName, pfnEngineMessage pfn)
{
	pfnEngineMessage Original = nullptr;

	auto Ptr = EngineMsgByName(szMsgName);

	if (Ptr != nullptr) {
		Original = Ptr->pfnParse;
		Ptr->pfnParse = pfn;
	}
	else {
		MessageBoxA(0, szMsgName, 0, MB_OK | MB_ICONERROR);
	}

	return Original;
}

void (Hud_Frame)(double time)
{
	oClientDll.pHudFrame(time);
	VisClockFrame(time);
}

int(Hud_Redraw)(float f, int force)
{
	SCREENINFO g_Screen;
	g_Screen.iSize = sizeof(g_Screen);
	oEngine.pfnGetScreenInfo(&g_Screen);

	auto index = 1;
	DrawString(50, 50, 1, 1, 1, 1, FONT_LEFT, "Client:");
	DrawString(50, 60, 1, 1, 1, 1, FONT_LEFT, "Gaitframe: %f", extra_info[index].client_anim_params.gaitframe);
	DrawString(50, 70, 1, 1, 1, 1, FONT_LEFT, "Gaityaw: %f", extra_info[index].client_anim_params.gaityaw);
	DrawString(50, 80, 1, 1, 1, 1, FONT_LEFT, "Prevgaitorigin: %f %f %f", extra_info[index].client_anim_params.m_prevgaitorigin[0], extra_info[index].client_anim_params.m_prevgaitorigin[1], extra_info[index].client_anim_params.m_prevgaitorigin[2]);
	DrawString(50, 90, 1, 1, 1, 1, FONT_LEFT, "Gaitmovement: %f", extra_info[index].client_anim_params.m_flGaitMovement);
	DrawString(50, 100, 1, 1, 1, 1, FONT_LEFT, "ClTime: %f", extra_info[index].client_anim_params.m_clTime);
	DrawString(50, 110, 1, 1, 1, 1, FONT_LEFT, "ClOldTime: %f", extra_info[index].client_anim_params.m_clOldTime);
	DrawString(50, 120, 1, 1, 1, 1, FONT_LEFT, "Angles: %f %f", extra_info[index].client_anim_params.angles[0], extra_info[index].client_anim_params.angles[1]);

	DrawString(g_Screen.iWidth - 50, 50, 1, 1, 1, 1, FONT_RIGHT, "Server:");
	DrawString(g_Screen.iWidth - 50, 60, 1, 1, 1, 1, FONT_RIGHT, "Gaitframe: %f", extra_info[index].server_anim_params.gaitframe);
	DrawString(g_Screen.iWidth - 50, 70, 1, 1, 1, 1, FONT_RIGHT, "Gaityaw: %f", extra_info[index].server_anim_params.gaityaw);

	DrawString(g_Screen.iWidth - 50, 80, 1, 1, 1, 1, FONT_RIGHT, "Prevgaitorigin: %f %f %f", extra_info[index].server_anim_params.m_prevgaitorigin[0], extra_info[index].server_anim_params.m_prevgaitorigin[1], extra_info[index].server_anim_params.m_prevgaitorigin[2]);
	DrawString(g_Screen.iWidth - 50, 90, 1, 1, 1, 1, FONT_RIGHT, "Gaitmovement: %f", extra_info[index].server_anim_params.m_flGaitMovement);
	DrawString(g_Screen.iWidth - 50, 100, 1, 1, 1, 1, FONT_RIGHT, "ClTime: %f", extra_info[index].server_anim_params.m_clTime);
	DrawString(g_Screen.iWidth - 50, 110, 1, 1, 1, 1, FONT_RIGHT, "ClOldTime: %f", extra_info[index].server_anim_params.m_clOldTime);

	return oClientDll.pHudRedrawFunc(f, force);
}

PVOID CaptureInterface(CreateInterfaceFn Interface, char* InterfaceName)
{
	PVOID dwPointer = (PVOID)(Interface(InterfaceName, 0));

	return dwPointer;
}

CreateInterfaceFn CaptureFactory(char* FactoryModule)
{
	CreateInterfaceFn Interface = 0;

	HMODULE hFactoryModule = GetModuleHandleA(FactoryModule);

	if (hFactoryModule) {
		Interface = (CreateInterfaceFn)(GetProcAddress(
			hFactoryModule, CREATEINTERFACE_PROCNAME));
	}

	return Interface;
}

void(__cdecl* pCL_ComputeClientInterpolationAmount)(usercmd_t* cmd);
void __cdecl CL_ComputeClientInterpolationAmount(usercmd_t* cmd)
{
	auto interp = oEngine.pfnGetCvarPointer("ex_interp");
	cmd->lerp_msec = interp->value * 1000;
}
void init_patchers()
{
	patchers["hw"] = std::make_unique<CDynPatcher>();
	patchers["client"] = std::make_unique<CDynPatcher>();
	patchers["sdl2"] = std::make_unique<CDynPatcher>();
	patchers["hw"]->Init("hw.dll");
	patchers["client"]->Init("client.dll");
	patchers["sdl2"]->Init("sdl2.dll");

	auto& ao = AO::Get(true);

	auto ptrScreenFade = ao.FindPattern("hw.dll", { "ScreenFade" });
	auto refScreenFade = ao.FindReference("hw.dll", { 0x68 }, ptrScreenFade);

	gEngine = ReadPtr<cl_enginefunc_t>(refScreenFade + 0x0D);
	memcpy(&oEngine, gEngine, sizeof(oEngine));

	gClientDll = ReadPtr<cldll_func_t>(refScreenFade + 0x13);
	memcpy(&oClientDll, gClientDll, sizeof(oClientDll));

	g_pStudio = (engine_studio_api_t*)ao.FindPatternIDA(
		"hw.dll",
		"68 *? ? ? ? 68 ? ? ? ? 6A ? FF D0 83 C4 ? 85 C0 75 ? 68 ? ? ? ? "
		"E8 ? ? ? ? 83 C4 ? E8 ? ? ? ? 5D");


	auto cls_signon = ao.FindPatternIDA("hw.dll", "A1 *? ? ? ? 83 C4 08 48");

	cls = (client_static_t*)(cls_signon - offsetof(client_static_t, signon));

	g_StudioRenderer = decltype(g_StudioRenderer)(ao.FindPatternIDA(
		"client.dll",
		"B9 *? ? ? ? E9 ? ? ? ? 90 90 90 90 90 90 83 7C 24 04 ?"));

	if (!g_StudioRenderer)
	{
		g_StudioRenderer = decltype(g_StudioRenderer)(ao.FindPatternIDA(
			"client.dll",
			"C7 06 *?? ?? ?? ?? 8B C6 5E C3"));
	}

	cl_parsefuncs = decltype(cl_parsefuncs)(
		(ao.FindPatternIDA("hw.dll", "BF *? ? ? ? 8B 04 B5 ? ? ? ?")) - 0x4);

	MSG_ReadByte_ = decltype(MSG_ReadByte_)(
		ao.FindPatternIDA("hw.dll", "[E8 *? ? ? ?] 88 45 F1"));
	MSG_ReadLong_ = decltype(MSG_ReadLong_)(
		ao.FindPatternIDA("hw.dll", "[E8 *? ? ? ?] F6 C3 40"));
	MSG_ReadBuf_ = decltype(MSG_ReadBuf_)(
		ao.FindPatternIDA("hw.dll", "55 8B EC A1 ?? ?? ?? ?? 8B 4D 08 8B"));

	HookEngineMsg("svc_timescale", Parse_Timescale);
	Parse_Time_Orig = HookEngineMsg("svc_time", Parse_Time);

	CreateInterfaceFn HW_Factory = CaptureFactory("hw.dll");
	g_pISurface = (vgui::ISurface*)(CaptureInterface(HW_Factory, VGUI_SURFACE_INTERFACE_VERSION));

	VGUI2_GetConsoleFont = decltype(VGUI2_GetConsoleFont)(ao.FindPatternIDA("hw.dll", "[E8 *?? ?? ?? ??] 50 8D 45 98"));

	patches.push_back(std::make_unique<MPatch<HUD_REDRAW_FUNC>>(
		gClientDll->pHudRedrawFunc, &Hud_Redraw, 4));
	patches.push_back(std::make_unique<MPatch<HUD_FRAME_FUNC>>(
		gClientDll->pHudFrame, &Hud_Frame, 4));
#if 1
	auto game = ao.FindPatternIDA("hw.dll", "8B 0D *?? ?? ?? ?? 8B 11 FF 52 ?? 84 C0 75 1C");
	auto appactive = (*reinterpret_cast<void***>(*(DWORD*)game) + 10);
	patches.push_back(std::make_unique<MPatch<APPACTIVE>>(
		(APPACTIVE*)appactive, &is_active_app, 4));
#endif

	oEngine.pfnRegisterVariable("hbf_debug_vis", "1.0", 0);
	hbf_vis_log = oEngine.pfnRegisterVariable("hbf_vis_log", "1", 0);
	oEngine.pfnAddCommand("hbf_mark_hitb", VisMarkHitboxes);
	oEngine.pfnAddCommand("hbf_mark_desync", VisMarkDesync);
	oEngine.pfnAddCommand("hbf_mark_sync", VisMarkSync);
	size_t renderfinal_index;
	if (g_pStudio->IsHardware())
		renderfinal_index = 21;
	else
		renderfinal_index = 20;

	 hook_vtable(g_StudioRenderer,
		 renderfinal_index,
		&CStudioModelRendererHook::StudioRenderFinal_Hook,
		 &CStudioModelRendererHook::StudioRenderFinal_Orig);

	// StudioProcessGait, after StudioEstimateGait (23) in CStudioModelRenderer's table
	hook_vtable(g_StudioRenderer,
		24,
		&CStudioModelRendererHook::StudioProcessGait_Hook,
		&CStudioModelRendererHook::StudioProcessGait_Orig);

#if 0
	 hook_vtable(g_StudioRenderer,
		 23,
		 &CStudioModelRendererHook::StudioEstimateGait_Hook,
		 &CStudioModelRendererHook::StudioEstimateGai_Orig);
	 hook_vtable(g_StudioRenderer,
		 26,
		 &CStudioModelRendererHook::StudioYawBlend_Hook,
		 &CStudioModelRendererHook::StudioYawBlend_Orig);


	 pCL_ComputeClientInterpolationAmount = decltype(pCL_ComputeClientInterpolationAmount)(ao.FindPatternIDA("hw.dll", "55 8B EC 51 D9 05 ?? ?? ?? ?? D8 1D ?? ?? ?? ?? 53"));

	 patchers["hw"]->HookFunctionCall(pCL_ComputeClientInterpolationAmount,
		 CL_ComputeClientInterpolationAmount);

#endif

}

static DWORD WINAPI Init(LPVOID dll)
try {
	init_patchers();

	return 0;
}
catch (const Win32Exception& e) {
	MessageBoxA(HWND_DESKTOP, e.what(), "Fatal Error", MB_ICONERROR);
	FreeLibraryAndExitThread(static_cast<HMODULE>(dll), e.code().value());
	return 0;
}
catch (const std::exception& e) {
	MessageBoxA(HWND_DESKTOP, e.what(), "Fatal Error", MB_ICONERROR);
	FreeLibraryAndExitThread(static_cast<HMODULE>(dll), -1);
	return 0;
}

BOOL Attach(HINSTANCE dll)
try {
	auto thread = CreateThread(NULL, 0, Init, dll, 0, NULL);
	if (!thread) {
		ThrowLastError();
	}
	CloseHandle(thread);

	return TRUE;
}
catch (const Win32Exception& e) {
	MessageBoxA(HWND_DESKTOP, e.what(), "Fatal Error", MB_ICONERROR);
	return FALSE;
}
catch (const std::exception& e) {
	MessageBoxA(HWND_DESKTOP, e.what(), "Fatal Error", MB_ICONERROR);
	return FALSE;
}

BOOL Detach(HINSTANCE dll)
{
	return TRUE;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved)
{
	switch (fdwReason) {
	case DLL_PROCESS_ATTACH:
		return Attach(hinstDLL);
	case DLL_PROCESS_DETACH:
		return Detach(hinstDLL);
	default:
		return FALSE;
	}
}


