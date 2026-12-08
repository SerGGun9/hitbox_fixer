#include "precompiled.h"

#if defined(__linux__) || defined(__APPLE__)
#define __fastcall
#endif
#include <subhook.h>
#include <lz4.h>
#include <algorithm>

cvar_t* sv_unlag;
cvar_t* sv_maxunlag;
cvar_t* sv_unlagpush;
cvar_t hf_hitbox_fix = { "hbf_enabled", "1", FCVAR_SERVER | FCVAR_PROTECTED, 1.0f, NULL };
cvar_t hf_debug = { "hbf_debug", "0", FCVAR_SERVER | FCVAR_PROTECTED, 0.0f, NULL };
cvar_t* phf_debug;
cvar_t hf_gait_clientframes = { "hbf_gait_clientframes", "1", FCVAR_SERVER | FCVAR_PROTECTED, 1.0f, NULL };
cvar_t* phf_gait_clientframes;
cvar_t hf_anim_drawn = { "hbf_anim_drawn", "0", FCVAR_SERVER | FCVAR_PROTECTED, 0.0f, NULL };
cvar_t* phf_anim_drawn;
cvar_t hf_lerp_shift = { "hbf_lerp_shift", "0", FCVAR_SERVER | FCVAR_PROTECTED, 0.0f, NULL };
cvar_t* phf_lerp_shift;
cvar_t hf_lerp_packet = { "hbf_lerp_packet", "1", FCVAR_SERVER | FCVAR_PROTECTED, 1.0f, NULL };
cvar_t* phf_lerp_packet;
cvar_t hf_view_clock = { "hbf_view_clock", "2", FCVAR_SERVER | FCVAR_PROTECTED, 2.0f, NULL };
cvar_t* phf_view_clock;
cvar_t hf_gait_log = { "hbf_gait_log", "0", FCVAR_SERVER | FCVAR_PROTECTED, 0.0f, NULL };
cvar_t* phf_gait_log;
cvar_t hf_respawn_restart = { "hbf_respawn_restart", "1", FCVAR_SERVER | FCVAR_PROTECTED, 1.0f, NULL };
cvar_t* phf_respawn_restart;
cvar_t hf_gait_tie = { "hbf_gait_tie", "1", FCVAR_SERVER | FCVAR_PROTECTED, 1.0f, NULL };
cvar_t* phf_gait_tie;
char g_GaitLogPath[MAX_PATH];
FILE* g_GaitLogFile = nullptr;
cvar_t* phf_hitbox_fix;


char g_ExecConfigCmd[MAX_PATH];
std::unique_ptr<players_api> api;
GameType_e g_eGameType;
const char CFG_FILE[] = "hbf.cfg";
extern server_studio_api_t IEngineStudio;
extern studiohdr_t* g_pstudiohdr;
extern float(*g_pRotationMatrix)[3][4];
extern float(*g_pBoneTransform)[128][3][4];
extern void CS_StudioProcessParams(int player, player_anim_params_s& params);
extern float StudioEstimateFrame(const player_anim_params_s& params, mstudioseqdesc_t* pseqdesc);
extern void StudioHoldPrevFrame(player_anim_params_s& params, studiohdr_t* pstudiohdr);
void ProcessAnimParams(int id, int host_id, player_anim_params_s& params, player_anim_params_s& prev_params, entity_state_s* state);
void UpdateClientAnimParams(int id, int host_id, player_anim_params_s& params);
void VectorMA(const vec_t* veca, float scale, const vec_t* vecm, vec_t* out);
sv_blending_interface_s** orig_ppinterface;
sv_blending_interface_s orig_interface;
// Resource counts
#define MAX_MODEL_INDEX_BITS		9	// sent as a short
#define MAX_MODELS			(1<<MAX_MODEL_INDEX_BITS)
qboolean nofind = false;
typedef int(*SV_BLENDING_INTERFACE_FUNC)(int, struct sv_blending_interface_s**, struct server_studio_api_s*, float*, float*);

// How many data slots to use when in multiplayer (must be power of 2)
#define MULTIPLAYER_BACKUP			64
constexpr int SV_UPDATE_BACKUP = MULTIPLAYER_BACKUP;
constexpr int SV_UPDATE_MASK = (SV_UPDATE_BACKUP - 1);

uint32_t ServerFrameId;
player_anim_params_s player_params[MAX_CLIENTS]{};


void InterpolateAngles(vec3_t start, vec3_t end, vec3_t& output, float frac);
float NormalizeYaw(float yaw);
float BitAngle(float fAngle, int numbits)
{
  if (numbits >= 32) {
    return fAngle;
  }

  unsigned int shift = (1 << numbits);
  unsigned int mask = shift - 1;

  int d = (int)(shift * fmod((double)fAngle, 360.0)) / 360;
  d &= mask;

  float angle = (float)(d * (360.0 / (1 << numbits)));


  if (angle > 180.0)
  {
    angle -= 360.0;
  }
  else if (angle < -180.0)
  {
    angle += 360.0;
  }

  return angle;
}

uint32_t MSG_ReadBits(int numbits, uint32_t& bitstream, int& bitPos) {
  uint32_t mask = (1 << numbits) - 1;
  uint32_t result = (bitstream >> bitPos) & mask;
  bitPos += numbits;
  return result;
}

void MSG_WriteBits(int numbits, uint32_t& bitstream, int& bitPos, uint32_t value) {
  uint32_t mask = (1 << numbits) - 1;
  bitstream |= (value & mask) << bitPos;
  bitPos += numbits;
}

float MSG_ReadAngleFromDelta(float baseAngle, int numbits, uint32_t& bitstream, int& bitPos) {
  int deltaBits = MSG_ReadBits(numbits, bitstream, bitPos);
  float deltaAngle = deltaBits * (360.0f / (1 << numbits));

  // Восстановить итоговый угол
  float resultAngle = baseAngle + deltaAngle;

  if (resultAngle >= 360.0f)
    resultAngle -= 360.0f;
  else if (resultAngle < 0.0f)
    resultAngle += 360.0f;

  return resultAngle;
}

void MSG_WriteAngleAsDelta(float baseAngle, float newAngle, int numbits, uint32_t& bitstream, int& bitPos) {
  float deltaAngle = newAngle - baseAngle;

  if (deltaAngle > 180.0f)
    deltaAngle -= 360.0f;
  else if (deltaAngle < -180.0f)
    deltaAngle += 360.0f;

  uint32_t deltaBits = static_cast<uint32_t>((deltaAngle * (1 << numbits)) / 360.0f) & ((1 << numbits) - 1);

  MSG_WriteBits(numbits, bitstream, bitPos, deltaBits);
}

// hbf_gait_log: updates merged into one line: a standing player only turns the legs to the body or sinks
// in place, or the player is dead
struct gait_log_run_s
{
  const char* label;
  int updates;
  float time_start;
  float time_end;
  float legs_start;
  float legs_end;
  float twist_start;
  float twist_end;
  float z_start;
  float z_end;
  float gaitframe_start;
  float gaitframe_end;
};

class AnimProcessor
{
public:
  static inline constexpr size_t k_MaxHistory = 64;
private:
  std::array<std::array<std::pair<uint32_t, player_ent_hist_params_s>, k_MaxHistory>, 32> history;
public:
  bool can_debug = false;
  player_anim_params_s processed_params[32];
  bool last_sent[32]{}; // per player: the latest packet carried it
  bool last_dead[32]{}; // per player: the latest state the packets carried was a dead one
  uint32_t respawn_hidden_from[32]{}; // hbf_respawn_restart: per player, the first packet it was kept out of, 0 = sent

  // hbf_respawn_restart: after a respawn the client draws the player sliding from its corpse to the spawn point (the
  // corpse's animtime stands still, so one step of its history spans the death), and whether its frames run past the
  // spawn state before the next one comes decides, below a millisecond of its clock, the side the standing legs
  // settle on and their turn speed. A player missing from the packet the delta is taken from comes as a new entity:
  // the client starts its history at the spawn point (as for a player that reappears, see `restart`).
  // Returns true while the player stays out of this viewer's packets
  bool hide_respawned(int id, bool enabled, bool alive, uint32_t out_seq, int delta_sequence)
  {
    if (!enabled)
    {
      respawn_hidden_from[id] = 0;
      return false;
    }

    if (respawn_hidden_from[id])
    {
      // delta_sequence: the last packet the client has (8 bits), the engine takes the delta from it (-1: no delta);
      // 64 packets at most, in case the client stops answering (the 8-bit comparison holds up to 128)
      const bool base_without = delta_sequence < 0 || ((delta_sequence - int(respawn_hidden_from[id])) & 0xFF) < 0x80;

      if (base_without || out_seq - respawn_hidden_from[id] > 64)
      {
        respawn_hidden_from[id] = 0;
        return false;
      }
      return true;
    }

    if (alive && last_sent[id] && last_dead[id])
    {
      respawn_hidden_from[id] = out_seq;
      return true;
    }
    return false;
  }

  // hbf_view_clock 2: the client's position history of each player, as its engine keeps it: an entry each time a
  // packet brings a new animtime (sent in whole hundredths of a second), at that time; a player that reappears in
  // the packets starts a new history
  struct client_entry_s
  {
    uint32_t seq; // packet that brought it
    double time;
    Vector origin;
    Vector angles;
    bool restart; // the history starts here
  };
  std::array<std::array<client_entry_s, k_MaxHistory>, 32> entries{};
  uint32_t entry_count[32]{};
  int last_anim_cs[32]{};

  // durations of the client frames (seconds, oldest first) the host sent in its latest packet
  static inline constexpr size_t k_MaxClientFrames = 96;
  float client_frames[k_MaxClientFrames]{};
  size_t client_frame_count = 0;
  uint32_t client_frames_packet = 0; // bumped with every packet, 0 = no frames recorded yet
  unsigned char client_msec[k_MaxClientFrames]{}; // hbf_gait_log: msec of those frames as the client sent them
  uint32_t gait_packet[32]{}; // per player: packet whose frames already drove its gait

  // hbf_view_clock: the client's view time runs with its frames, not in steps with the packets
  static inline constexpr float k_ExtrapMax = 1.2f; // ex_extrapmax: the client draws up to 1.2 of the last step
  std::array<std::pair<uint32_t, float>, k_MaxHistory> packet_times{}; // outgoing sequence -> server time it was sent
  // hbf_view_clock 2: outgoing sequence -> the time the packet tells the client (svc_time): sv.time as a float.
  // Not gpGlobals: a bot's command in the same server frame (pfnRunPlayerMove) leaves its own time and frametime
  // there, and the packet would be ~10 ms off
  std::array<std::pair<uint32_t, double>, k_MaxHistory> packet_clock_times{};
  uint32_t frames_ack = 0; // the newest packet the client had when it sent the frames of the latest packet
  double frame_times[k_MaxClientFrames]{}; // server time of each of those frames
  double frame_mean_ms = 0; // mean msec of the client's frames
  double frame_spread_ms = 0; // mean distance of msec from it
  double frame_phase_ms = 0.5; // how far the client's clock was past its last whole millisecond, estimated
  bool frame_mean_valid = false;
  bool frame_steady = false; // the client's frames are of one length (msec differs from the mean by 0.5 at most)
  double view_lag = 0; // mean of (frame time - send time of the newest packet the client had), seconds
  bool view_lag_valid = false;
  // hbf_view_clock 2, cl_cmdrate below fps: which frame of a command got a packet. The client reads packets at the
  // start of a frame, so a frame drawn at least `arrival` after a packet was sent (server clock; the frame's time is
  // counted back from when its command arrived) had it. The last frame of every command shows where that is: it had the
  // packet the command acknowledges and not the one after it. arrival is the middle of the bounds these give, each let
  // go by k_ArrivalRelax per command so that one late packet is forgotten. (The engine's latency, used before, is the
  // time to the acknowledgement minus the update interval and holds the client's wait for its next command: at
  // cl_cmdrate 72 the clock went 3-8 ms ahead in 2 commands of 3). Not measured while the client loads: its frames
  // there are 32 ms and longer, and their bounds kept arrival at 45-49 ms into the game, so the first frame of the
  // first command of two after entering got the packet of the entering frame (tests 2026-12-07 and 08: every such
  // entry, 4; the clock 0.41 ms off for one of them). With only the upper bound measured, arrival is that bound (in the
  // replay of those commands 3 of the 4 frames then get the client's packet)
  static inline constexpr double k_ArrivalRelax = 0.00002;
  double arrival_low = 0; // the longest time after sending at which a last frame did not have the packet yet
  double arrival_high = 0; // the shortest time after sending at which a last frame had its newest packet
  bool arrival_low_valid = false;
  bool arrival_high_valid = false;
  float view_past_newest[32]{}; // hbf_gait_log: per player, view time of the last frame minus the newest packet it had

  // hbf_view_clock 2: the client's clock (cl.time) frame by frame, and for every frame of the latest packet the
  // picture its command was aimed at: the one the client drew in that frame right after sending the command, the only
  // picture that shows the command's view angles (where the shot went) together with the players
  struct client_render_s
  {
    double time; // cl.time
    uint32_t packet; // newest packet the client had
    float length; // seconds, the frame's clock step (cl.time - cl.oldtime)
    float likely_length; // seconds, the most likely length of that frame on its own (likely_frame_ms)
    bool valid;
    char event; // hbf_gait_log: 's' the clock started from the estimate, 'g' the client takes the first packet with
                // the game, 'j' it takes the packet's time (more than 0.1 s off it); both from the next frame on
  };
  client_render_s renders[k_MaxClientFrames]{};
  client_render_s clock_frame{}; // the latest frame
  bool clock_running = false; // the clock goes on into the next frame
  double clock_base = 0; // the client's clock in a frame minus its frame counter (below) in the frame before, seconds
  bool clock_clamped = false; // the latest correction was cut at 7.5 ms: the client corrects again in the next frame
  double clock_rest = 0; // what that correction left of its difference, seconds
  uint32_t frame_packet = 0; // the newest packet the client had in its latest frame (0: no frame yet)
  bool renders_valid = false; // every frame of the latest packet has its picture
  // hbf_view_clock 2: the first frames of the latest packet, up to the one that takes the first packet with the game: the
  // client draws no players in them (test 2026-12-07, retry with a standing bot in that packet: no picture of that frame
  // in hbf_vis.log, the legs' phase in the next one is one frame's step, the module's was two)
  size_t undrawn_frames = 0;

  // hbf_view_clock 2: the client's frame counter, the sum of its frame lengths (ms). msec of a frame is the whole
  // milliseconds the counter crossed in it, and the client's frame limiter (Host_FilterTime) makes no frame shorter
  // than 1 / (fps + 0.5) s: fps 31 while it loads, up to and including the frame that takes the first packet with the
  // game, fps_max after it. So the counter is at least the larger of where msec puts it and the frame before plus that
  // length: at fps 144 every frame of msec 6 instead of 7 sets this bound within 0.08 ms of the counter. The estimate
  // is the bound plus half of the part of a millisecond the counter moves by per frame (or back by, the smaller). The
  // client's clock keeps the counter's part of a millisecond: it moves by whole milliseconds (or by 7.5) except when it
  // takes a packet's time (test 2026-12-06: msec of all 6000 frames, clock of 9000)
  static inline constexpr double k_LoadingFrameMs = 1000.0 / 31.5;
  static inline constexpr size_t k_EnterFrames = 64;
  double counter_whole = 0; // msec added up
  double counter_low = 0; // the bound
  double counter_estimates[k_MaxClientFrames]{}; // in each frame of the latest packet
  double counter_last = 0; // in the latest frame
  double counter_step = 0; // how far it moved in the latest frame: the client's clock step in the next one
  bool counter_valid = false;
  double game_frame_ms = 0; // the shortest frame at the client's fps_max (0: not known yet)
  float long_frames = 0; // share of frames longer than that by a millisecond: the client does not keep its fps_max
  // entering the server: 1 = PutInServer (its spawn message writes the client data once more), 2 = the next client data
  // goes into the first packet with the game, 3 = it is sent (enter_packet), 4 = the client took it
  int enter_state = 0;
  uint32_t enter_packet = 0;
  // the frames after the one that took it, until fps_max is known and 64 of them are in: the counter in a later frame,
  // less the shortest frames in between, bounds the counter in that frame from above. The bound from below, by the
  // loading frames before it, is loose (~0.25 ms)
  unsigned char enter_msec[k_EnterFrames]{};
  size_t enter_count = 0;
  double enter_whole = 0;
  double enter_low = 0;
  double enter_used = 0; // where the clock takes the counter to be in that frame
  // the counter before that frame, by the loading frames: the frame can be long (test 2026-12-06, first entry after the
  // game started: 47.75 ms, msec 47), so its length is the counter in it less this one, not a loading frame
  double enter_prev_whole = 0;
  double enter_prev_low = 0;
  double enter_prev = 0; // where the clock takes the counter to be before that frame
  bool enter_settled = false;
  float gait_prev_yaw[32]{}; // per player: yaw at the end of the previous gait update
  bool gait_prev_yaw_valid[32]{};

  // hbf_gait_log: the host's client rates, measured over one-second windows
  double rate_window_start = 0;
  uint32_t rate_frames = 0;
  uint32_t rate_packets = 0;
  double rate_frame_seconds = 0;
  float fps_real = 0; // client frames per real second
  float fps_by_msec = 0; // client frames per second of their own durations (differs if the client rounds msec)
  float packets_per_sec = 0;
  char cvar_values[4][16]{}; // fps_max, cl_updaterate, cl_cmdrate, ex_interp
  float ex_interp = 0; // the client draws players ex_interp behind its clock (0: not known yet)
  double next_cvar_query = 0;
  double next_snapshot[32]{};
  bool gait_was_moving[32]{};
  bool gait_mark[32]{}; // per player: hbf_mark was pressed, log its next update
  char gait_mark_label[16]{}; // hbf_mark's argument: hitb, desync or sync from hitbox_vis (what the user saw), may be empty
  gait_log_run_s gait_run[32]{}; // per player: merged updates not written yet
  char viewer_line[256]{}; // the viewer's rates as last written
  // hbf_gait_log: client frames and packets still to write after the host entered the server or drew a frame of
  // 50 ms or more. The client's clock moves by whole milliseconds, except when it takes a packet's time (more than
  // 0.1 s off it): only then is its part of a millisecond set. These lines show whether the server can know it
  int clock_trace_frames = 0;
  int clock_trace_packets = 0;
  uint32_t debug_packet = 0; // hbf_debug: outgoing sequence of the packet that carries the latest debug data
  int debug_bytes = 0; // hbf_debug: size of that data, taken off the rate once the packet is sent
  // hbf_gait_tie: per player, the turn added to the yaw this viewer gets, and the yaw (as sent) it was found for;
  // for hbf_gait_log, the step and the way that set it
  float tie_turn[32]{};
  float tie_turn_yaw[32]{};
  float tie_step[32]{};
  float tie_way[32]{};
  static inline constexpr float k_TieWindow = 0.5f;
  static inline constexpr float k_TieMargin = 2.0f;
  static inline constexpr uint32_t k_TieWay = 4;

  // hbf_gait_tie: the client turns a moving player's legs around when its yaw is more than 120 degrees off the step it
  // draws (StudioEstimateGait), and the module repeats that from the same entries. Right on 120 the float rounding of
  // the client's positions decides it (up to ~0.6 degrees on the shortest step it counts as walking, 5 u/s at 144 fps),
  // and the module can't repeat that rounding: a bot frozen at +-105 and pushed by shots ends the push in diagonal
  // steps of the 1/32 position grid, 120.004 degrees off (test 2026-12-08: every stop with the legs on the other side
  // of the body and every gait desync began there). From the entry whose step comes within 0.5 degrees of 120, the yaw
  // this viewer gets is turned until that step is 2 degrees off 120, until the player turns; the module draws and hits
  // with the yaw it sent. The side: where the way it moves over the last entries lies, so that the frames between this
  // step and the ones around it (a push ends in alternating steps of the grid around its way) stay off 120 too. Taken
  // from this step alone, and with a 2 degree window, the turn changed sides within a push (2.0.4.15: 234 times in a
  // test). Returns the yaw to send
  float tie_free_yaw(int id, float yaw, const Vector& origin, bool new_entry)
  {
    const float sent = BitAngle(yaw, 16);

    if (sent != tie_turn_yaw[id])
      tie_turn[id] = 0;

    tie_turn_yaw[id] = sent;

    if (new_entry && last_sent[id] && entry_count[id])
    {
      const auto* from = &entries[id][(entry_count[id] - 1) % k_MaxHistory];
      const float dx = origin.x - from->origin.x;
      const float dy = origin.y - from->origin.y;

      if (dx || dy)
      {
        const float step = float(atan2(dy, dx) * (180 / M_PI));

        if (fabs(fabs(NormalizeYaw(sent + tie_turn[id] - step)) - 120.0f) < k_TieWindow)
        {
          for (uint32_t back = 2; back <= k_TieWay && back <= entry_count[id] && !from->restart; back++)
            from = &entries[id][(entry_count[id] - back) % k_MaxHistory];

          const float wx = origin.x - from->origin.x;
          const float wy = origin.y - from->origin.y;
          const float way = wx || wy ? float(atan2(wy, wx) * (180 / M_PI)) : step;
          const float twist = NormalizeYaw(sent - step);
          const float side = fabs(NormalizeYaw(sent - way)) - 120.0f;
          tie_turn[id] = copysign(120.0f + copysign(k_TieMargin, side), twist) - twist;
          tie_step[id] = step;
          tie_way[id] = way;
        }
      }
    }
    return yaw + tie_turn[id];
  }

  void add_history(int id, uint32_t out_seq, int delta_sequence, entity_state_t* state, bool sent, bool tie)
  {
    // a player the packet does not carry (out of PVS, EF_NODRAW): its state holds leftovers of another entity
    if (!sent)
    {
      last_sent[id] = false;
      return;
    }

    player_ent_hist_params_s params;
    params.sequence = state->sequence;
    params.gaitsequence = state->gaitsequence;
    params.frame = uint32_t(state->frame);

    params.angles.x = BitAngle(state->angles.x, 16);
    params.angles.z = BitAngle(state->angles.z, 16);

    params.origin.x = int(state->origin.x * 32) / 32.f;
    params.origin.y = int(state->origin.y * 32) / 32.f;
    params.origin.z = int(state->origin.z * 32) / 32.f;


    // animtime as the client decodes it: the engine sends whole hundredths before the packet's time,
    // (int)(sv.time * 100) - (int)(animtime * 100), and the client takes them off the packet time it got as a float
    // (svc_time). Right on a hundredth the float can fall into the next or the previous one, and so does the client's
    // animtime; the state after it then often brings no new one (logs of 2.0.3.42: 5 such packets, each a position
    // mismatch of one step on the run). With sv_rehlds_local_gametime 0.
    // The engine sends it only when it differs in the state the delta is taken from (the client's latest packet,
    // `delta_sequence`, 8 bits; -1: no delta); otherwise the client keeps what it decoded there. Taken anew in every
    // packet, a standing player's animtime moved by a hundredth on such a packet and back on the next one: two
    // entries the client did not get (test 2026-12-06: a bot 3 units lower 0.24 s early, its running legs a frame off)
    params.sent_animtime = state->animtime;
    const uint32_t from_seq = out_seq - ((out_seq - uint32_t(delta_sequence)) & 0xFF);
    const auto& from = history[id][from_seq % k_MaxHistory];

    if (delta_sequence >= 0 && from.first == from_seq && from.second.sent_animtime == state->animtime)
    {
      params.anim_cs = from.second.anim_cs;
    }
    else
    {
      const double server_time = api->GetServerTime();
      params.anim_cs = int(double(float(server_time)) * 100.0) -
        (int(server_time * 100.0) - int(double(state->animtime) * 100.0));
    }
    params.animtime = float(params.anim_cs / 100.0);
    params.framerate = state->framerate;
    params.controller[0] = state->controller[0];
    params.controller[1] = state->controller[1];
    params.controller[2] = state->controller[2];
    params.controller[3] = state->controller[3];
    params.blending[0] = state->blending[0];
    params.blending[1] = state->blending[1];
    params.sendtime = gpGlobals->time;

    // the client starts a player that reappears in the packets from this state, without interpolation
    params.nointerp = (state->effects & EF_NOINTERP) || !last_sent[id];
    const bool new_entry = !last_sent[id] || params.anim_cs != last_anim_cs[id];

    if (tie)
      state->angles.y = tie_free_yaw(id, state->angles.y, params.origin, new_entry);
    else
      tie_turn[id] = 0;

    params.angles.y = BitAngle(state->angles.y, 16);

    if (new_entry)
    {
      auto& entry = entries[id][entry_count[id]++ % k_MaxHistory];
      // the client keeps the entry time as a float (DT_TIMEWINDOW_8): past 256 s on the map it is up to 15 us off the
      // hundredth, past 512 s up to 30
      entry = { out_seq, double(params.animtime), params.origin, params.angles, !last_sent[id] };
    }
    last_anim_cs[id] = params.anim_cs;
    last_sent[id] = true;
    last_dead[id] = state->health <= 0;

    history[id][out_seq % k_MaxHistory] = { out_seq, params };
    packet_times[out_seq % k_MaxHistory] = { out_seq, params.sendtime };
  }
  // hbf_view_clock: how long a client frame really lasted. msec counts whole milliseconds of the client's clock,
  // so the frame lies within 1 ms of it, shifted by how far that clock was past its last whole millisecond.
  // A client at its fps limit draws frames of one length (144.5 fps: 6.92 ms, sent as msec 7 and sometimes 6):
  // the mean length, kept inside that window. Frames of changing length: msec as it is
  double frame_length_ms(int msec)
  {
    if (!frame_mean_valid)
    {
      frame_mean_ms = msec;
      frame_mean_valid = true;
    }
    frame_steady = frame_spread_ms < 0.6;

    const double start = msec - frame_phase_ms;
    const double length = frame_steady ? clamp<double>(frame_mean_ms, start, start + 0.999) : msec;

    frame_phase_ms += length - msec;
    frame_spread_ms += (fabs(msec - frame_mean_ms) - frame_spread_ms) * 0.02;
    frame_mean_ms += (msec - frame_mean_ms) * 0.02;
    return length;
  }

  // hbf_view_clock: calibrates the view clock with one packet of frames. The client sent it after its last frame,
  // the earlier frames were drawn their lengths before. (Smoothing these times along the frame lengths, 2.0.3.33,
  // put the leg animation out of phase with the client after pushes: the parse time itself fits better.)
  // The view clock runs with it at a mean offset such that the mean view stays where hbf_lerp_packet measured it
  // (the newest packet the client had - lerp + one update interval)
  void calibrate_view_clock(double now, uint32_t ack)
  {
    frames_ack = ack;

    double later = 0;

    for (size_t i = client_frame_count; i-- > 0;)
    {
      frame_times[i] = now - later;
      later += clamp<float>(client_frames[i], 0.0f, 1.0f);
    }

    const auto& sent = packet_times[ack % k_MaxHistory];

    if (sent.first != ack || !ack)
      return;

    for (size_t i = client_frame_count; i-- > 0;)
    {
      const double lag = frame_times[i] - sent.second;
      const double dt = clamp<float>(client_frames[i], 0.0f, 1.0f);

      if (!view_lag_valid || fabs(lag - view_lag) > 0.25)
      {
        view_lag = lag;
        view_lag_valid = true;
      }
      else
      {
        view_lag += (lag - view_lag) * std::min(1.0, dt);
      }
    }
  }

  // hbf_view_clock 2: the bounds of `arrival` from the last frame of a packet of frames. A bound that contradicts the
  // other one is left out: a lost packet looks like one that has not arrived yet
  void measure_arrival(uint32_t ack, double now_clock)
  {
    const auto& had = packet_clock_times[ack % k_MaxHistory];
    const auto& next = packet_clock_times[(ack + 1) % k_MaxHistory];

    if (ack && had.first == ack)
    {
      const double after = now_clock - had.second;

      if (!arrival_low_valid || after > arrival_low)
      {
        arrival_high = arrival_high_valid ? std::min(after, arrival_high + k_ArrivalRelax) : after;
        arrival_high_valid = true;
      }
    }

    if (next.first == ack + 1)
    {
      const double after = now_clock - next.second;

      if (!arrival_high_valid || after < arrival_high)
      {
        arrival_low = arrival_low_valid ? std::max(after, arrival_low - k_ArrivalRelax) : after;
        arrival_low_valid = true;
      }
    }
  }

  // hbf_view_clock 2: the shortest frame the client's limiter allows now (0: not known, the counter goes by msec)
  double counter_limit() const
  {
    if (enter_state >= 1 && enter_state < 4)
      return k_LoadingFrameMs;

    return game_frame_ms > 0 && long_frames < 0.1f ? game_frame_ms : 0.0;
  }

  // the most likely length of the frame the counter moved by `step` in: the bound moves by the shortest frame, and when
  // msec puts the counter further on, by all that the frames since were longer at once (less than a millisecond), while
  // most frames are the shortest (test 2026-12-06: 68% within 0.002 ms). So a step under the shortest frame plus a
  // millisecond is taken as the shortest frame, for the client's thresholds: by the step, the legs of a player slowing
  // through 5 u/s stopped a frame early in 2 stops of 151 (replay of the test's frames: error 0.020 ms -> 0.014)
  double likely_frame_ms(double step) const
  {
    const double shortest = counter_limit();
    return shortest > 0 && step < shortest + 1.0 ? shortest : step;
  }

  static double counter_bias(double limit)
  {
    if (limit <= 0)
      return 0.5;

    const double part = limit - floor(limit);
    return 0.5 * std::min(part, 1.0 - part);
  }

  void count_frame(unsigned char msec, double limit)
  {
    counter_whole += msec;
    counter_low = counter_valid ? std::max(counter_whole, counter_low + limit) : counter_whole;
    counter_low = std::min(counter_low, counter_whole + 0.999);
    counter_valid = true;
  }

  // the counter before the frame that took the first packet with the game, between its bounds: from below the loading
  // frames, from above its whole milliseconds and the bound of the counter in that frame (high) less a loading frame
  double entered_before(double high) const
  {
    const double low = enter_prev_low;
    return (low + std::max(low, std::min(enter_prev_whole + 1.0, high - k_LoadingFrameMs))) * 0.5;
  }

  // the frames after the client took the first packet with the game, counted again from that frame once fps_max is
  // known: the bound in the latest one, and where the counter was in that frame (between its bounds)
  void count_entered(double limit)
  {
    double whole = enter_whole;
    double low = enter_low;
    double high = enter_whole + 1.0;

    for (size_t k = 0; k < enter_count; k++)
    {
      whole += enter_msec[k];
      low = std::min(std::max(whole, low + limit), whole + 0.999);
      high = std::min(high, whole + 1.0 - (k + 1) * limit);
    }
    counter_whole = whole;
    counter_low = low;

    enter_used = (enter_low + std::max(enter_low, high)) * 0.5;

    // the clock counts from the counter before that frame
    const double before = entered_before(high);
    clock_base -= (before - enter_prev) * 0.001;
    enter_prev = before;

    if (enter_count == 1)
      counter_last = enter_used;
  }

  // the counter in a frame, given the newest packet the client had in it
  double counter_frame(unsigned char msec, uint32_t packet)
  {
    const double limit = counter_limit();

    if (enter_state == 4 && !enter_settled)
    {
      if (enter_count < k_EnterFrames)
        enter_msec[enter_count++] = msec;

      if (limit > 0)
        count_entered(limit);
      else
        count_frame(msec, 0.0);

      enter_settled = enter_count == k_EnterFrames;
    }
    else
    {
      if (enter_state == 3)
      {
        enter_prev_whole = counter_whole;
        enter_prev_low = counter_low;
      }
      count_frame(msec, limit);
    }

    if (game_frame_ms > 0 && (enter_state == 0 || enter_state == 4))
      long_frames += (float(msec > ceil(game_frame_ms)) - long_frames) * 0.05f;

    const double estimate = counter_low + counter_bias(limit);

    // the client takes the first packet with the game in this frame, a loading one
    if (enter_state == 3 && int32_t(packet - enter_packet) >= 0)
    {
      enter_state = 4;
      enter_whole = counter_whole;
      enter_low = counter_low;
      enter_used = estimate;
      enter_prev = entered_before(counter_whole + 1.0);
      enter_count = 0;
      enter_settled = false;
    }
    return estimate;
  }

  // hbf_view_clock 2: runs the client's clock over the frames of the latest packet the way its engine does (test
  // 2026-12-06: 4470 of 4476 frames): a frame's clock is the frame before's plus the frame counter's step in that
  // frame; after a frame that had a new packet the clock moves by the whole milliseconds it was past that packet's
  // time (at most 7.5; cut at 7.5 it moves again in the frame after by the whole milliseconds of the rest of that
  // difference, unless that frame has a new packet: tests 2026-12-06 to 08, the client's clock in all 17 entries;
  // computed again from the frame's clock, which has gone on by a frame, it was 0.5 ms off from the third frame after
  // entering in 5 of them and after a freeze in one), more than 0.1 s off it takes
  // that time. The packet a frame had: the acknowledged one for the last frame of the packet, for the earlier ones the
  // packets sent `arrival` or more before them (until it is measured: its upper bound, before that the engine's latency
  // + 1 ms). now_clock: sv.time
  // when the packet of frames arrived. The clock starts when the client takes the first packet with the game after
  // entering: its clock jumps to that packet's time (the spawn message set it more than 0.1 s back) plus the length of
  // this frame, and keeps the counter's part of a millisecond from there. Otherwise it starts at the estimate, and its
  // part of a millisecond is that of the estimate
  void simulate_client_clock(uint32_t ack, double view_ahead, double rtt, double now_clock)
  {
    renders_valid = client_frame_count > 0;

    if (!renders_valid)
      return;

    if (enter_state == 0 || enter_state == 4)
      measure_arrival(ack, now_clock);

    const double arrival = arrival_low_valid && arrival_high_valid ? (arrival_low + arrival_high) * 0.5
      : arrival_high_valid ? arrival_high : rtt + 0.001;
    const double last_frame_time = frame_times[client_frame_count - 1];

    for (size_t i = 0; i < client_frame_count; i++)
    {
      uint32_t packet = frame_packet ? frame_packet : ack;

      if (i + 1 == client_frame_count || int32_t(ack - packet) < 0)
      {
        packet = ack;
      }
      else
      {
        const double frame_clock = now_clock - (last_frame_time - frame_times[i]);

        for (uint32_t seq = packet + 1; int32_t(ack - seq) >= 0; seq++)
        {
          const auto& sent = packet_clock_times[seq % k_MaxHistory];

          if (sent.first != seq || frame_clock - sent.second < arrival)
            break;

          packet = seq;
        }
      }
      const bool new_packet = packet != frame_packet;
      frame_packet = packet;

      const bool enters = enter_state == 3;
      const double step = counter_step;

      counter_estimates[i] = counter_frame(client_msec[i], packet);

      // the counter in the frame before, as the clock takes it now (the frame that took the first packet with the game
      // is placed again by the frames after it)
      const double before = counter_last;
      counter_step = enters && enter_state == 4 ? enter_used - enter_prev : counter_estimates[i] - before;
      counter_last = counter_estimates[i];

      // the clock runs on from the frame before: without it the frame's time is only the estimate
      renders_valid = renders_valid && clock_running;

      double time = clock_base + before * 0.001;
      char event = 0;

      if (!clock_running && view_lag_valid)
      {
        time = frame_times[i] + view_ahead - view_lag;
        clock_base = time - before * 0.001;
        clock_running = true;
        event = 's';
      }
      const bool has_time = clock_running;
      const auto& sent = packet_clock_times[packet % k_MaxHistory];

      if (enters && enter_state == 4)
      {
        const auto& entered = packet_clock_times[enter_packet % k_MaxHistory];

        if (entered.first == enter_packet)
        {
          clock_base = entered.second - enter_prev * 0.001;
          clock_running = true;
          event = 'g';
        }
        clock_clamped = false;
        undrawn_frames = i + 1;
      }
      else if (has_time && sent.first == packet && (new_packet || clock_clamped))
      {
        const double delta = new_packet ? time - sent.second : clock_rest;

        if (fabs(delta) > 0.1)
        {
          clock_base -= delta;
          clock_clamped = false;
          event = 'j';
        }
        else
        {
          const double whole = trunc(delta * 1000.0);
          const double moved = clamp(whole, -7.5, 7.5) * 0.001;
          clock_base -= moved;
          clock_clamped = fabs(whole) > 7.5;
          clock_rest = delta - moved;
        }
      }
      else
      {
        clock_clamped = false;
      }
      renders_valid = renders_valid && has_time;
      clock_frame = { time, packet, float(step * 0.001), float(likely_frame_ms(step) * 0.001), has_time, event };

      // the picture this frame's command was aimed at: drawn in this frame, after the command
      renders[i] = clock_frame;
    }
  }

  // hbf_view_clock 2: where the client draws a player at view time view_time, from the packets up to `newest`: between
  // the two entries of its position history around that time, past the newest one up to 1.2 of the last step; a
  // view time older than every entry but the newest shows the one before the newest. sequence: of the newest state
  bool client_view_history(int id, uint32_t newest, double view_time, Vector& origin, Vector& angles, int& sequence)
  {
    const player_ent_hist_params_s* current = nullptr;

    for (uint32_t back = 0; back < k_MaxHistory && !current; back++)
    {
      const auto& [seq, hist] = history[id][(newest - back) % k_MaxHistory];

      if (seq && seq == newest - back)
        current = &hist;
    }

    if (!current)
      return false;

    sequence = current->sequence;

    // the entries the client had, newest first, back to where the history starts
    const client_entry_s* list[k_MaxHistory];
    size_t count = 0;

    for (uint32_t n = entry_count[id]; n-- > 0 && entry_count[id] - n <= k_MaxHistory && count < k_MaxHistory;)
    {
      const auto& entry = entries[id][n % k_MaxHistory];

      if (int32_t(entry.seq - newest) > 0)
        continue;

      list[count++] = &entry;

      if (entry.restart)
        break;
    }

    if (!count)
      return false;

    size_t next = 0;
    size_t prev = count > 1 ? 1 : 0;

    for (size_t k = 1; k < count; k++)
    {
      if (view_time > list[k]->time)
      {
        next = k - 1;
        prev = k;
        break;
      }
    }
    const auto& from = *list[prev];
    const auto& to = *list[next];
    const float frac = to.time != from.time ? clamp(float((view_time - from.time) / (to.time - from.time)), 0.0f, k_ExtrapMax) : 1.0f;

    origin = from.origin + (to.origin - from.origin) * frac;

    vec3_t start = { from.angles.x, from.angles.y, from.angles.z };
    vec3_t end = { to.angles.x, to.angles.y, to.angles.z };
    vec3_t result;
    InterpolateAngles(start, end, result, frac);
    angles = Vector(result[0], result[1], result[2]);
    return true;
  }

  // hbf_view_clock: where the client draws a player at view time view_time, from the states it had received up to
  // packet `newest`: between the two states around that time, past the newest one along its last step (up to
  // ex_extrapmax), never across a state it does not interpolate into (EF_NOINTERP, reappearing: it restarts there).
  // sequence: of the state it draws toward, it decides the death pose (see process_anims)
  bool client_view(int id, uint32_t last_out, uint32_t newest, double view_time, Vector& origin, Vector& angles, int& sequence)
  {
    auto usable = [last_out, newest](uint32_t seq)
    {
      return seq != 0 && int32_t(last_out - seq) > 0 && int32_t(last_out - seq) <= int32_t(k_MaxHistory) && int32_t(newest - seq) >= 0;
    };

    uint32_t restart = 0;

    for (auto& [seq, hist] : history[id])
    {
      if (usable(seq) && hist.nointerp && (!restart || int32_t(seq - restart) > 0))
        restart = seq;
    }

    const player_ent_hist_params_s* from = nullptr;
    const player_ent_hist_params_s* prev = nullptr;
    const player_ent_hist_params_s* next = nullptr;
    uint32_t from_seq = 0;

    for (auto& [seq, hist] : history[id])
    {
      if (!usable(seq) || (restart && int32_t(seq - restart) < 0))
        continue;

      if (hist.sendtime <= view_time)
      {
        if (!from || hist.sendtime > from->sendtime)
        {
          from = &hist;
          from_seq = seq;
        }
      }
      else if (!next || hist.sendtime < next->sendtime)
      {
        next = &hist;
      }
    }

    if (!from && !next)
      return false;

    // before the oldest state it has: the oldest one
    if (!from)
    {
      origin = next->origin;
      angles = next->angles;
      sequence = next->sequence;
      return true;
    }

    float frac = 1.0f;
    const player_ent_hist_params_s* to = from;
    sequence = (next ? next : from)->sequence;

    if (next)
    {
      to = next;
      frac = next->sendtime > from->sendtime ? float((view_time - from->sendtime) / (next->sendtime - from->sendtime)) : 1.0f;
      prev = from;
    }
    else if (from_seq != restart)
    {
      // past the newest state: along the step that led to it
      for (auto& [seq, hist] : history[id])
      {
        if (!usable(seq) || (restart && int32_t(seq - restart) < 0) || hist.sendtime >= from->sendtime)
          continue;

        if (!prev || hist.sendtime > prev->sendtime)
          prev = &hist;
      }

      if (prev && from->sendtime > prev->sendtime)
        frac = std::min(float((view_time - prev->sendtime) / (from->sendtime - prev->sendtime)), k_ExtrapMax);
    }

    if (!prev)
    {
      origin = from->origin;
      angles = from->angles;
      return true;
    }

    origin = prev->origin + (to->origin - prev->origin) * frac;

    vec3_t start = { prev->angles.x, prev->angles.y, prev->angles.z };
    vec3_t end = { to->angles.x, to->angles.y, to->angles.z };
    vec3_t result;
    InterpolateAngles(start, end, result, frac);
    angles = Vector(result[0], result[1], result[2]);
    return true;
  }

  bool process_anims(int id, uint32_t last_out, uint32_t recv_seq, double lerp, double update_interval, player_anim_params_s& params)
  {
    // only states really sent in the last k_MaxHistory packets count (empty or stale slots are skipped)
    auto is_recent = [last_out](uint32_t seq)
    {
      return seq != 0 && int32_t(last_out - seq) > 0 && int32_t(last_out - seq) <= int32_t(k_MaxHistory);
    };

    // the newest state the client had received: the acknowledged packet or the last one before it
    player_ent_hist_params_s* to_lerp = nullptr;
    uint32_t to_seq = 0;

    for (auto& [seq, hist] : history[id])
    {
      if (is_recent(seq) && int32_t(recv_seq - seq) >= 0 && (!to_lerp || int32_t(seq - to_seq) > 0))
      {
        to_lerp = &hist;
        to_seq = seq;
      }
    }

    if (!to_lerp)
      return false;

    // position and angles like the client renders them: lerp_msec behind, between the two received
    // states around that moment, on the time the packets were sent (the player's own animtime may stall)
    // hbf_lerp_packet: the client's clock keeps running past the newest packet, tests showed its view is
    // one update interval later (best match at 101 upd/s, fits 60 and 30 that lagged with a fixed shift)
    // hbf_lerp_shift (test): moves that moment, to measure how far it is from the real one
    const double view_ahead = (phf_lerp_packet->value ? update_interval : 0.0) + phf_lerp_shift->value * 0.001;
    const float render_time = float(to_lerp->sendtime - lerp + view_ahead);
    player_ent_hist_params_s* from = nullptr;
    player_ent_hist_params_s* next = nullptr;

    for (auto& [seq, hist] : history[id])
    {
      if (!is_recent(seq) || int32_t(to_seq - seq) < 0)
        continue;

      if (hist.sendtime <= render_time)
      {
        if (!from || hist.sendtime > from->sendtime)
          from = &hist;
      }
      else if (!next || hist.sendtime < next->sendtime)
      {
        next = &hist;
      }
    }

    // the animation: from the newest state (the engine's entity state) or, with hbf_anim_drawn 1 (test),
    // from the state the client draws the position toward
    const player_ent_hist_params_s* anim = phf_anim_drawn->value ? (next ? next : from) : to_lerp;

    const int old_sequence = params.sequence;
    params.sequence = std::max(anim->sequence, 0);
    params.gaitsequence = anim->gaitsequence;
    params.frame = uint32_t(anim->frame);

    params.origin = to_lerp->origin;
    params.angles = to_lerp->angles;

    // the client clock (cl.time): the view time plus the interpolation, the same moment the position is taken at
    params.m_clOldTime = params.m_clTime;
    params.m_clTime = float(to_lerp->sendtime + view_ahead);

    params.animtime = anim->animtime;
    params.framerate = anim->framerate;

    // a state the client does not interpolate into (respawn, teleport, reappearing) resets its latched
    // animation: no blend out of the sequence before it (the death pose after a respawn)
    if (to_lerp->nointerp)
    {
      params.prevsequence = params.sequence;
      params.sequencetime = 0;
    }
    // sequence has changed: the client blends out of the old one for 0.2 s. prevsequence got the new
    // sequence here, so the blend went from the new sequence's frame 0 instead of the old pose
    else if (params.sequence != old_sequence)
    {
      params.sequencetime = params.animtime + 0.01f;

      // save current blends to right lerping from last sequence
      for (int i = 0; i < 2; i++)
        params.prevseqblending[i] = params.blending[i];
      params.prevsequence = old_sequence;
    }

    // copy controllers
    for (int i = 0; i < 4; i++)
    {
      if (anim->controller[i] != params.controller[i])
        params.prevcontroller[i] = params.controller[i];
    }

    // copy blends
    for (int i = 0; i < 2; i++)
      params.prevblending[i] = params.blending[i];

    params.controller[0] = anim->controller[0];
    params.controller[1] = anim->controller[1];
    params.controller[2] = anim->controller[2];
    params.controller[3] = anim->controller[3];
    params.blending[0] = anim->blending[0];
    params.blending[1] = anim->blending[1];

    // the client takes the sequence from the state it interpolates to, so a respawn switches the
    // animation together with the position: no moment of a living player standing over its corpse
    params.render_sequence = (next ? next : from)->sequence;

    // render time older than the history: the oldest known state, newer than everything: the newest
    if (!from)
    {
      params.origin = next->origin;
      params.angles = next->angles;
    }
    else if (!next)
    {
      params.origin = from->origin;
      params.angles = from->angles;
    }
    else
    {
      vec3_t delta;
      VectorSubtract(next->origin, from->origin, delta);

      // a teleport (spawn) is not interpolated, like in the engine's lag compensation
      if (next->nointerp || fabs(delta[0]) > 128 || fabs(delta[1]) > 128 || fabs(delta[2]) > 128)
      {
        params.origin = next->origin;
        params.angles = next->angles;
      }
      else
      {
        const float frac = next->sendtime > from->sendtime ? (render_time - from->sendtime) / (next->sendtime - from->sendtime) : 1.0f;

        VectorMA(from->origin, frac, delta, params.origin);
        InterpolateAngles(from->angles, next->angles, params.angles, frac);
      }
    }

    return true;
  }


};
AnimProcessor PlayerAnimProcessor[32];

// client frames that drive the gait of one player while its anim params are updated (hbf_gait_clientframes)
struct gait_frames_s
{
  const float* frames;
  const float* likely; // hbf_view_clock 2: the most likely length of each frame, for the client's thresholds (null: frames)
  size_t count;
  float prev_yaw;
  bool has_prev_yaw;
  mstudioseqdesc_t* seqdesc; // gait sequence, set by StudioProcessGait
  const Vector* points; // hbf_view_clock: where the client drew the player on each frame
  const float* yaws; // and its yaw
  const int* sequences; // and the sequence of the state it drew toward
  int host_id; // for hbf_gait_log
  int player_id;
};
gait_frames_s* g_gait_frames = nullptr;

constexpr int k_ObsInEye = 4; // OBS_IN_EYE

void GaitLogWrite(const char* text, bool console);
const char* GaitLogName(int id);
void GaitLogClock(int host_id, uint32_t sequence, uint32_t ack, bool simulated);

// remembers how long each client frame of this packet lasted: every usercmd is one client frame
void RecordClientFrames(int host_id, usercmd_t* cmds, int dropped, int numbackup, int numcmds)
{
  if (host_id < 0 || host_id >= 32)
    return;

  auto host_client = api->GetClient(host_id);

  if (!host_client || host_client->fakeclient)
    return;

  auto& processor = PlayerAnimProcessor[host_id];
  processor.client_frame_count = 0;
  processor.undrawn_frames = 0;

  auto add = [&processor](unsigned char msec)
  {
    const double length_ms = processor.frame_length_ms(msec);
    processor.rate_frame_seconds += msec * 0.001;

    if (processor.client_frame_count < AnimProcessor::k_MaxClientFrames)
    {
      processor.client_msec[processor.client_frame_count] = msec;
      processor.client_frames[processor.client_frame_count++] = float((phf_view_clock->value ? length_ms : msec) * 0.001);
    }
  };

  // same order the engine runs them in (SV_ParseMove): lost commands first, then the new ones
  if (dropped < 24)
  {
    int lost = dropped;

    for (; lost > numbackup; lost--)
      add(host_client->lastcmd.msec);

    for (; lost > 0; lost--)
      add(cmds[numcmds + lost - 1].msec);
  }

  for (int i = numcmds - 1; i >= 0; i--)
    add(cmds[i].msec);

  if (!++processor.client_frames_packet)
    processor.client_frames_packet = 1;

  processor.calibrate_view_clock(gpGlobals->time, host_client->netchan.incoming_acknowledged);

  if (phf_view_clock->value >= 2)
  {
    const double view_ahead = phf_lerp_packet->value ? host_client->next_messageinterval : 0.0;
    processor.simulate_client_clock(host_client->netchan.incoming_acknowledged, view_ahead, std::max(0.0f, host_client->latency),
      api->GetServerTime());
  }

  if (phf_gait_log->value)
    GaitLogClock(host_id, uint32_t(host_client->netchan.incoming_sequence),
      uint32_t(host_client->netchan.incoming_acknowledged), phf_view_clock->value >= 2);

  // client rates for hbf_gait_log
  const double now = api->GetRealTime();

  processor.rate_frames += processor.client_frame_count;
  processor.rate_packets++;

  if (!processor.rate_window_start)
  {
    processor.rate_window_start = now;
  }
  else if (now - processor.rate_window_start >= 1.0)
  {
    const double elapsed = now - processor.rate_window_start;

    processor.fps_real = float(processor.rate_frames / elapsed);
    processor.fps_by_msec = processor.rate_frame_seconds > 0 ? float(processor.rate_frames / processor.rate_frame_seconds) : 0.0f;
    processor.packets_per_sec = float(processor.rate_packets / elapsed);
    processor.rate_window_start = now;
    processor.rate_frames = 0;
    processor.rate_packets = 0;
    processor.rate_frame_seconds = 0;
  }
}

void SV_EstablishTimeBase_Hook(IRehldsHook_SV_EstablishTimeBase* chain, IGameClient* game_client, usercmd_s* cmds, int dropped, int numbackup, int numcmds)
{
  RecordClientFrames(game_client->GetId(), cmds, dropped, numbackup, numcmds);
  chain->callNext(game_client, cmds, dropped, numbackup, numcmds);
}
subhook_t Server_GetBlendingInterfaceHook{};

subhook_t GetProcAddressHook{};
subhook_t dlsymHook{};
std::unordered_map<uint32_t, AnimProcessor*> cvar_requests;

// hbf_gait_log: which host asked for which of its cvars
std::unordered_map<uint32_t, std::pair<int, int>> gait_cvar_requests;
const char* const k_GaitLogCvars[4] = { "fps_max", "cl_updaterate", "cl_cmdrate", "ex_interp" };

void CvarValue2_PreHook(const edict_t* pEnt, int requestID, const char* cvarName, const char* cvarValue)
{
  auto gait_request = gait_cvar_requests.find(requestID);

  if (gait_request != gait_cvar_requests.end())
  {
    auto [host_id, cvar] = gait_request->second;
    gait_cvar_requests.erase(gait_request);

    snprintf(PlayerAnimProcessor[host_id].cvar_values[cvar], sizeof(PlayerAnimProcessor[host_id].cvar_values[cvar]), "%s", cvarValue);

    // hbf_view_clock 2: the client draws players ex_interp behind its clock (the engine raises it to 1 / cl_updaterate)
    if (!strcmp(k_GaitLogCvars[cvar], "ex_interp") && atof(cvarValue) > 0)
      PlayerAnimProcessor[host_id].ex_interp = clamp<float>(float(atof(cvarValue)), 0.001f, 0.1f);

    // hbf_view_clock 2: no frame of the client is shorter than 1 / (fps_max + 0.5) s, fps_max 20 at least with more
    // than one player (Host_FilterTime). Up to 100 without fps_override, which is not asked: then its frames are longer
    // and the frame counter goes by msec (long_frames)
    if (!strcmp(k_GaitLogCvars[cvar], "fps_max") && atof(cvarValue) > 0)
      PlayerAnimProcessor[host_id].game_frame_ms = 1000.0 / (std::max(atof(cvarValue), 20.0) + 0.5);
    RETURN_META(MRES_IGNORED);
  }
  auto found = cvar_requests.find(requestID);
  if (found == cvar_requests.end())
  {
    RETURN_META(MRES_IGNORED);
  }
  bool* can_debug = &found->second->can_debug;

  *can_debug = false;
  cvar_requests.erase(requestID);

  if (!strcmp(cvarValue, "Bad CVAR request"))
  {
    RETURN_META(MRES_IGNORED);
  }

  if (strcmp(cvarValue, "1.0"))
  {
    RETURN_META(MRES_IGNORED);
  }
  *can_debug = true;;

  RETURN_META(MRES_IGNORED);
}


void (PutInServer)(edict_t* pEntity)
{
  if (!pEntity)
  {
    RETURN_META(MRES_IGNORED);
  }
  auto host_id = ENTINDEX(pEntity);

  auto m_RequestId = MAKE_REQUESTID(PLID);
  PlayerAnimProcessor[host_id - 1] = {};

  // hbf_view_clock 2: the spawn message (SV_WriteSpawn, right after this) tells the client the server's time and writes
  // its client data (not to a proxy); the first packet with the game comes after it
  const auto spawned = api->GetClient(host_id - 1);

  if (spawned && !spawned->fakeclient)
    PlayerAnimProcessor[host_id - 1].enter_state = spawned->proxy ? 2 : 1;

  if (phf_gait_log->value && spawned && !spawned->fakeclient)
  {
    PlayerAnimProcessor[host_id - 1].clock_trace_frames = 3000;
    PlayerAnimProcessor[host_id - 1].clock_trace_packets = 3000;

    char text[160];
    snprintf(text, sizeof(text), "[%.3f] ck %s spawn svc %.6f out %u\n", gpGlobals->time, GaitLogName(host_id - 1),
      double(float(api->GetServerTime())), unsigned(spawned->netchan.outgoing_sequence));
    GaitLogWrite(text, false);
  }
  cvar_requests[m_RequestId] = &PlayerAnimProcessor[host_id - 1];
  g_engfuncs.pfnQueryClientCvarValue2(pEntity, "hbf_debug_vis", m_RequestId);
  RETURN_META(MRES_IGNORED);
}

void UTIL_ServerPrint(const char* fmt, ...)
{
  va_list argptr;
  char string[1024];

  va_start(argptr, fmt);
  vsprintf(string, fmt, argptr);
  va_end(argptr);

  SERVER_PRINT(string);
}

void VectorMA(const vec_t* veca, float scale, const vec_t* vecm, vec_t* out)
{
  out[0] = scale * vecm[0] + veca[0];
  out[1] = scale * vecm[1] + veca[1];
  out[2] = scale * vecm[2] + veca[2];
}
void (PlayerPreThinkPre)(edict_t* pEntity)
{
  auto host_id = ENTINDEX(pEntity) - 1;
  auto _host_client = api->GetClient(host_id);
  client_t* cl;
  float cl_interptime = 0.f;
  entity_state_t* state;
  int i;
  client_frame_t* frame;
  vec3_t origin;
  vec3_t delta;
  vec3_t angles;
  vec3_t mins;
  vec3_t maxs;

  nofind = 1;
  if (_host_client->fakeclient)
    RETURN_META(MRES_IGNORED);

  if (!MDLL_AllowLagCompensation() || sv_unlag->value == 0.0f || !_host_client->lw || !_host_client->lc)
  {
    RETURN_META(MRES_IGNORED);
  }

  if (api->GetMaxClients() <= 1 || !_host_client->active)
    RETURN_META(MRES_IGNORED);

  nofind = 0;

  // the client settings, asked every 5 seconds: ex_interp for hbf_view_clock 2, all of them for hbf_gait_log
  if (api->GetRealTime() >= PlayerAnimProcessor[host_id].next_cvar_query)
  {
    PlayerAnimProcessor[host_id].next_cvar_query = api->GetRealTime() + 5.0;

    for (int cvar = 0; cvar < 4; cvar++)
    {
      auto request_id = MAKE_REQUESTID(PLID);
      gait_cvar_requests[request_id] = { host_id, cvar };
      g_engfuncs.pfnQueryClientCvarValue2(pEntity, k_GaitLogCvars[cvar], request_id);
    }
  }

  size_t frame_index = SV_UPDATE_MASK & (_host_client->netchan.incoming_acknowledged);
  frame = &_host_client->frames[frame_index];
  float clientLatency = frame->ping_time;

  if (sv_maxunlag->value != 0.0f)
  {
    if (clientLatency >= sv_maxunlag->value)
      clientLatency = sv_maxunlag->value;
  }

  cl_interptime = _host_client->lastcmd.lerp_msec / 1000.0f;

  if (cl_interptime > 0.1)
    cl_interptime = 0.1f;

  if (_host_client->next_messageinterval > cl_interptime)
    cl_interptime = (float)_host_client->next_messageinterval;

  // hbf_view_clock: needs the client's frames (ReHLDS) and a calibrated clock
  auto& host_processor = PlayerAnimProcessor[host_id];
  const bool view_clock = phf_view_clock->value && host_processor.client_frame_count && host_processor.view_lag_valid;

  // hbf_view_clock 2: the picture each command was aimed at, by the client's own clock, ex_interp behind it
  const bool client_clock = phf_view_clock->value >= 2 && view_clock && host_processor.renders_valid;
  const double client_interp = host_processor.ex_interp > 0 ? host_processor.ex_interp : cl_interptime;
  const auto& last_render = host_processor.renders[host_processor.client_frame_count ? host_processor.client_frame_count - 1 : 0];
  const double view_ahead = (phf_lerp_packet->value ? _host_client->next_messageinterval : 0.0) + phf_lerp_shift->value * 0.001;


  for (i = 0; i < frame->entities.num_entities; i++)
  {
    state = &frame->entities.entities[i];

    if (state->number <= 0)
      continue;

    if (state->number > api->GetMaxClients())
      break; // players are always in the beginning of the list, no need to look more


    cl = api->GetClient(state->number - 1);
    if (cl == _host_client || !cl->active)
      continue;
    auto client_id = state->number - 1;


    auto& processor = PlayerAnimProcessor[host_id];
    auto& params = processor.processed_params[client_id];

    processor.process_anims(client_id, _host_client->netchan.outgoing_sequence,
      client_clock ? last_render.packet : _host_client->netchan.incoming_acknowledged, cl_interptime, _host_client->next_messageinterval, params);

    // hbf_view_clock: the client's view time on each frame of this packet, the last one gives the pose for the
    // command; its clock (cl.time) is the view time plus the interpolation
    Vector frame_points[AnimProcessor::k_MaxClientFrames];
    float frame_yaws[AnimProcessor::k_MaxClientFrames];
    int frame_sequences[AnimProcessor::k_MaxClientFrames];
    float frame_lengths[AnimProcessor::k_MaxClientFrames];
    float frame_likely[AnimProcessor::k_MaxClientFrames];
    bool frame_view = false;

    if (client_clock)
    {
      frame_view = true;

      for (size_t k = 0; k < processor.client_frame_count; k++)
      {
        frame_lengths[k] = processor.renders[k].length;
        frame_likely[k] = processor.renders[k].likely_length;
      }

      for (size_t k = processor.client_frame_count; k-- > 0 && frame_view;)
      {
        const auto& render = processor.renders[k];
        // the engine draws at a float view time (hw.dll: fld ex_interp, fsubr cl.time, fstp dword): past 256 s on the
        // map it moves in steps of 30 us, past 512 s of 61, past 1024 s of 122
        const double view_time = float(render.time - client_interp + phf_lerp_shift->value * 0.001);
        Vector angles;
        frame_view = processor.client_view_history(client_id, render.packet, view_time, frame_points[k], angles, frame_sequences[k]);
        frame_yaws[k] = angles.y;

        if (frame_view && k + 1 == processor.client_frame_count)
        {
          params.origin = frame_points[k];
          params.angles = angles;
          params.render_sequence = frame_sequences[k];
          params.m_clTime = render.time;
          params.m_clOldTime = render.time - render.length;

          const auto& newest = processor.packet_times[render.packet % AnimProcessor::k_MaxHistory];
          processor.view_past_newest[client_id] = newest.first == render.packet ? float(view_time - newest.second) : 0.0f;
        }
      }
    }
    else if (view_clock)
    {
      const double view_shift = view_ahead - cl_interptime - processor.view_lag;
      frame_view = true;

      for (size_t k = processor.client_frame_count; k-- > 0 && frame_view;)
      {
        Vector angles;
        const double frame_time = processor.frame_times[k];
        frame_view = processor.client_view(client_id, _host_client->netchan.outgoing_sequence, processor.frames_ack,
          frame_time + view_shift, frame_points[k], angles, frame_sequences[k]);
        frame_yaws[k] = angles.y;

        if (frame_view && k + 1 == processor.client_frame_count)
        {
          params.origin = frame_points[k];
          params.angles = angles;
          params.render_sequence = frame_sequences[k];
          params.m_clTime = float(frame_time + view_shift + cl_interptime);

          const auto& newest = processor.packet_times[processor.frames_ack % AnimProcessor::k_MaxHistory];
          processor.view_past_newest[client_id] = newest.first == processor.frames_ack ? float(frame_time + view_shift - newest.second) : 0.0f;
        }
      }
    }

    // the client turns the legs once per rendered frame: replay the frames of this packet, once per player
    gait_frames_s gait{};
    gait.host_id = host_id;
    gait.player_id = client_id;

    // the client does not draw the player it watches in first person (HUD_AddEntity): its legs stand still
    const bool watched_in_eye = pEntity->v.iuser1 == k_ObsInEye && pEntity->v.iuser2 == state->number;

    if (watched_in_eye)
    {
      g_gait_frames = &gait;
    }
    else if (phf_gait_clientframes->value && processor.client_frames_packet)
    {
      if (processor.gait_packet[client_id] != processor.client_frames_packet)
      {
        // the yaw is turned smoothly across the frames only if the previous packet showed this player too
        gait.prev_yaw = processor.gait_prev_yaw[client_id];
        gait.has_prev_yaw = processor.gait_prev_yaw_valid[client_id] && processor.gait_packet[client_id] + 1 == processor.client_frames_packet;
        // the client draws no players before it has the game: their legs start in the frame after
        const size_t first = std::min(processor.undrawn_frames, processor.client_frame_count);
        gait.frames = (client_clock ? frame_lengths : processor.client_frames) + first;
        gait.likely = client_clock ? frame_likely + first : nullptr;
        gait.count = processor.client_frame_count - first;

        if (frame_view)
        {
          gait.points = frame_points + first;
          gait.yaws = frame_yaws + first;
          gait.sequences = frame_sequences + first;
        }
        processor.gait_packet[client_id] = processor.client_frames_packet;
      }
      g_gait_frames = &gait;
    }
    UpdateClientAnimParams(client_id, host_id, params);
    g_gait_frames = nullptr;

    if (gait.count)
    {
      processor.gait_prev_yaw[client_id] = params.angles[1];
      processor.gait_prev_yaw_valid[client_id] = true;
    }
    player_params[client_id] = params;


  }
  RETURN_META(MRES_IGNORED);
}


// one gait estimation step: the client renderer runs it once per frame, returns the movement of the step.
// threshold_dt: the frame's length for the 5 u/s threshold, its most likely one when only that is known
float GaitStep(player_anim_params_s& params, const Vector& origin, float yaw, float dt, float threshold_dt)
{
  Vector est_velocity = origin - params.m_prevgaitorigin;
  params.m_prevgaitorigin = origin;

  float movement = est_velocity.Length();

  if (dt <= 0 || movement / threshold_dt < 5)
  {
    movement = 0;

    est_velocity.x = 0;
    est_velocity.y = 0;
  }

  double flYaw = yaw - params.gaityaw;


  if (params.render_sequence > 100) {
    params.gaityaw += flYaw;
    return movement;
  }
  if (!est_velocity.x && !est_velocity.y)
  {  
    float flYawDiff = flYaw - (double)(int)(360 * (int64_t)(0.0027777778 * flYaw));

    if (flYawDiff > 180.0)
      flYawDiff -= 360.0;

    if (flYawDiff < -180.0)
      flYawDiff += 360.0;

    flYaw = fmod(float(flYaw), 360.0);

    if (flYaw < -180)
      flYaw += 360;

    else if (flYaw > 180)
      flYaw -= 360;

    if (flYaw > -5.0 && flYaw < 5.0)
      params.m_flYawModifier = 0.050000001;

    if (flYaw < -90.0 || flYaw > 90.0)
      params.m_flYawModifier = 3.5;

    if (dt < 0.25)
      flYawDiff *= params.m_flYawModifier;

     flYawDiff *= dt;

     if ((double)(int)abs((int64_t)flYawDiff) < 0.1)
      flYawDiff = 0;

    params.gaityaw += flYawDiff;
    params.gaityaw = params.gaityaw - (int)(params.gaityaw / 360) * 360;
    return 0;
  }

  params.gaityaw = (atan2(est_velocity.y, est_velocity.x) * (180 / M_PI));

  if (params.gaityaw > 180)
    params.gaityaw = 180;

  if (params.gaityaw < -180)
    params.gaityaw = -180;

  return movement;
}

// walking backwards: the legs face the other way and the gait plays in reverse
void GaitReverse(player_anim_params_s& params, float yaw, float& movement)
{
  if (!movement)
    return;

  float flYaw = fmod(yaw - params.gaityaw, 360.0f);

  if (flYaw < -180)
    flYaw += 360;

  else if (flYaw > 180)
    flYaw -= 360;

  const float maxyaw = 120.0;

  if (flYaw > maxyaw)
  {
    params.gaityaw -= 180;
    movement = -movement;
  }
  else if (flYaw < -maxyaw)
  {
    params.gaityaw += 180;
    movement = -movement;
  }
}

void GaitAdvanceFrame(player_anim_params_s& params, mstudioseqdesc_t* pseqdesc, float movement, float dt)
{
  // calc gait frame
  if (pseqdesc->linearmovement.x > 0.0f)
    params.gaitframe += (movement / pseqdesc->linearmovement.x) * pseqdesc->numframes;
  else
    params.gaitframe += params.framerate * pseqdesc->fps * dt;

  // do modulo
  params.gaitframe -= int(params.gaitframe / pseqdesc->numframes) * pseqdesc->numframes;

  if (params.gaitframe < 0)
    params.gaitframe += pseqdesc->numframes;
}

float NormalizeYaw(float yaw)
{
  yaw = fmod(yaw, 360.0f);

  if (yaw < -180)
    yaw += 360;

  else if (yaw > 180)
    yaw -= 360;

  return yaw;
}

void GaitLogWrite(const char* text, bool console)
{
  if (!g_GaitLogFile && g_GaitLogPath[0])
    g_GaitLogFile = fopen(g_GaitLogPath, "a");

  if (g_GaitLogFile)
  {
    fputs(text, g_GaitLogFile);
    fflush(g_GaitLogFile);
  }

  if (console)
    SERVER_PRINT(text);
}

// what one gait update did, for hbf_gait_log
struct gait_log_stats_s
{
  float legs_before;
  float turn_speed_before;
  Vector start;
  Vector delta;
  int frames;
  int walking_frames;
  int long_frames;
  float min_dt;
  float max_dt;
  float max_speed;
  float gaitframe_before;
};

const char* GaitLogName(int id)
{
  auto client = api->GetClient(id);
  return client && client->edict ? STRING(client->edict->v.netname) : "?";
}

// hbf_gait_log: writes the merged updates of a player, if any
void GaitLogFlushRun(int host_id, int player)
{
  auto& run = PlayerAnimProcessor[host_id].gait_run[player];

  if (!run.updates)
    return;

  char z[48] = "";

  if (run.z_end != run.z_start)
    snprintf(z, sizeof(z), " | z %.2f->%.2f", run.z_start, run.z_end);

  char text[320];
  snprintf(text, sizeof(text), "[%.3f-%.3f] %s>%s %s x%d | legs %.1f->%.1f tw %.1f->%.1f gf %.2f->%.2f%s\n",
    run.time_start, run.time_end, GaitLogName(host_id), GaitLogName(player), run.label, run.updates,
    run.legs_start, run.legs_end, run.twist_start, run.twist_end, run.gaitframe_start, run.gaitframe_end, z);

  GaitLogWrite(text, false);
  run.updates = 0;
}

// hbf_gait_log: the viewer's real rates and settings, written when they change
void GaitLogViewer(int host_id)
{
  auto& processor = PlayerAnimProcessor[host_id];
  auto host_client = api->GetClient(host_id);
  const float updates = host_client && host_client->next_messageinterval > 0 ? float(1.0 / host_client->next_messageinterval) : 0.0f;
  const int lerp_msec = host_client ? host_client->lastcmd.lerp_msec : 0;
  char line[sizeof(processor.viewer_line)];

  const double arrival_ms = processor.arrival_low_valid && processor.arrival_high_valid ? (processor.arrival_low + processor.arrival_high) * 500.0 : -1.0;

  snprintf(line, sizeof(line), "%s: fps %.0f (by msec %.0f), cmd %.0f/s, upd %.0f/s, lerp %d ms, clock lag %.0f ms, arrival %.0f ms | fps_max %s, cl_updaterate %s, cl_cmdrate %s, ex_interp %s",
    GaitLogName(host_id), processor.fps_real, processor.fps_by_msec, processor.packets_per_sec, updates, lerp_msec, processor.view_lag * 1000.0, arrival_ms,
    processor.cvar_values[0], processor.cvar_values[1], processor.cvar_values[2], processor.cvar_values[3]);

  if (!strcmp(line, processor.viewer_line))
    return;

  memcpy(processor.viewer_line, line, sizeof(line));

  char text[sizeof(line) + 32];
  snprintf(text, sizeof(text), "[%.3f] viewer %s\n", gpGlobals->time, line);
  GaitLogWrite(text, true);
}

// hbf_gait_log: the client frames of the latest packet and the clock run over them (simulated), while a trace is on
// or when the clock started again. A frame: the packet's sequence - frames after it in the packet
void GaitLogClock(int host_id, uint32_t sequence, uint32_t ack, bool simulated)
{
  auto& processor = PlayerAnimProcessor[host_id];

  for (size_t i = 0; i < processor.client_frame_count; i++)
  {
    if (processor.client_msec[i] >= 50)
    {
      processor.clock_trace_frames = std::max(processor.clock_trace_frames, 1500);
      processor.clock_trace_packets = std::max(processor.clock_trace_packets, 1500);
    }
  }

  for (size_t i = 0; i < processor.client_frame_count; i++)
  {
    const auto& render = processor.renders[i];
    // the frame that takes the first packet with the game has no clock yet: its event is written without it
    const char event = simulated ? render.event : 0;

    if (processor.clock_trace_frames <= 0 && !event)
      continue;

    if (processor.clock_trace_frames > 0)
      processor.clock_trace_frames--;

    const char* name = event == 's' ? " start" : event == 'g' ? " enter" : event == 'j' ? " jump" : "";
    char clock[64];

    if (simulated && render.valid)
      snprintf(clock, sizeof(clock), " t %.6f pk %u%s", render.time, render.packet, name);
    else
      snprintf(clock, sizeof(clock), "%s", name);

    // ph: the frame counter's part of a millisecond as the clock takes it (hbf_view_clock 2)
    const double counter = processor.counter_estimates[i];
    char text[200];
    snprintf(text, sizeof(text), "[%.3f] ck %s %u-%u ack %u msec %u len %.4f ph %.3f%s\n", gpGlobals->time,
      GaitLogName(host_id), sequence, unsigned(processor.client_frame_count - 1 - i), ack, processor.client_msec[i],
      processor.client_frames[i] * 1000.0, counter - floor(counter), clock);
    GaitLogWrite(text, false);
  }
}

// hbf_gait_log: the server's time each packet tells the host (svc_time), while its clock trace is on
void (UpdateClientDataPost)(const edict_t* ent, int sendweapons, clientdata_t* cd)
{
  const int host_id = ent ? ENTINDEX(const_cast<edict_t*>(ent)) - 1 : -1;

  if (host_id < 0 || host_id >= 32)
    RETURN_META(MRES_IGNORED);

  auto& processor = PlayerAnimProcessor[host_id];
  const auto client = api->GetClient(host_id);

  // hbf_view_clock 2: the time this packet tells the client (packet_clock_times). The spawn message writes the client
  // data too, it is not a packet with the game
  if (processor.enter_state == 1)
  {
    processor.enter_state = 2;
  }
  else if (client)
  {
    const uint32_t out = client->netchan.outgoing_sequence;
    processor.packet_clock_times[out % AnimProcessor::k_MaxHistory] = { out, double(float(api->GetServerTime())) };

    if (processor.enter_state == 2)
    {
      processor.enter_packet = out;
      processor.enter_state = 3;
    }
  }

  if (phf_gait_log->value && processor.clock_trace_packets > 0)
  {
    PlayerAnimProcessor[host_id].clock_trace_packets--;

    char text[128];
    snprintf(text, sizeof(text), "[%.3f] cp %s out %u svc %.6f\n", gpGlobals->time, GaitLogName(host_id),
      client ? unsigned(client->netchan.outgoing_sequence) : 0u, double(float(api->GetServerTime())));
    GaitLogWrite(text, false);
  }
  RETURN_META(MRES_IGNORED);
}

void GaitLogUpdate(const player_anim_params_s& params, const gait_frames_s& gait, const gait_log_stats_s& stats)
{
  auto& processor = PlayerAnimProcessor[gait.host_id];
  const int player = gait.player_id;
  const bool walking = stats.walking_frames > 0;
  const bool was_walking = processor.gait_was_moving[player];
  const Vector end = stats.start + stats.delta;
  const float moved = stats.delta.Length();
  const float legs_turn = NormalizeYaw(params.gaityaw - stats.legs_before);
  const float twist = NormalizeYaw(params.angles[1] - params.gaityaw);
  const float time = gpGlobals->time;
  const char* reason = nullptr;
  bool console = true;

  processor.gait_was_moving[player] = walking;

  // hbf_gait_log 2: every step of a moving player on its own line
  const bool steps = phf_gait_log->value >= 2;

  if (moved > 64)
    reason = "teleport (spawn)";
  else if (stats.long_frames)
    reason = "client frame of 0.25 s or longer: legs jump to the body";
  else if (params.m_flYawModifier != stats.turn_speed_before)
    reason = "legs turn speed changed";
  else if (steps && walking && moved < 0.25f)
    reason = "MICRO-MOVE COUNTED AS WALKING";
  else if (steps && walking != was_walking)
    reason = walking ? "starts walking" : "stops walking";

  // merged into one line: a moving player (hbf_gait_log 1), a standing one turns the legs to the body or sinks
  // in place, or a dead one
  const char* merge = nullptr;

  if (!processor.gait_mark[player])
  {
    if (params.render_sequence > 100)
      merge = "dead";
    else if (!reason && !steps && (walking || was_walking))
      merge = "moving";
    else if (!reason && !walking && (moved > 0 || legs_turn != 0))
      merge = "standing";
  }

  if (merge)
  {
    auto& run = processor.gait_run[player];

    if (run.updates && run.label != merge)
      GaitLogFlushRun(gait.host_id, player);

    if (!run.updates)
    {
      run.label = merge;
      run.time_start = time;
      run.legs_start = stats.legs_before;
      run.twist_start = NormalizeYaw(params.angles[1] - stats.legs_before);
      run.z_start = stats.start.z;
      run.gaitframe_start = stats.gaitframe_before;
    }
    run.updates++;
    run.time_end = time;
    run.legs_end = params.gaityaw;
    run.twist_end = twist;
    run.z_end = end.z;
    run.gaitframe_end = params.gaitframe;
    return;
  }
  GaitLogFlushRun(gait.host_id, player);

  const double now = api->GetRealTime();

  if (phf_gait_log->value >= 2 && now >= processor.next_snapshot[player])
  {
    processor.next_snapshot[player] = now + 1.0;

    if (!reason)
    {
      reason = "snapshot";
      console = false;
    }
  }

  char marked[96];

  if (processor.gait_mark[player])
  {
    processor.gait_mark[player] = false;
    snprintf(marked, sizeof(marked), "MARK (hbf_mark%s%s)%s%s", processor.gait_mark_label[0] ? " " : "", processor.gait_mark_label,
      reason ? ", " : "", reason ? reason : "");
    reason = marked;
    console = true;
  }

  if (!reason)
    return;

  GaitLogViewer(gait.host_id);

  char turn[48] = "";
  char long_frames[24] = "";

  // time between the newest packet the client had and the one before it: a late packet makes the client draw ahead
  const auto& newest = processor.packet_times[processor.frames_ack % AnimProcessor::k_MaxHistory];
  const auto& before = processor.packet_times[(processor.frames_ack - 1) % AnimProcessor::k_MaxHistory];
  const float packet_gap = newest.first == processor.frames_ack && before.first + 1 == processor.frames_ack ? newest.second - before.second : 0.0f;

  if (params.m_flYawModifier != stats.turn_speed_before)
    snprintf(turn, sizeof(turn), " turn %.2f->%.2f", stats.turn_speed_before, params.m_flYawModifier);

  if (stats.long_frames)
    snprintf(long_frames, sizeof(long_frames), " long %d", stats.long_frames);

  char text[512];
  snprintf(text, sizeof(text),
    "[%.3f] %s>%s %s | legs %.1f->%.1f body %.1f tw %.1f%s | fr %d (%.0f-%.0f ms) walk %d%s max %.0f u/s"
    " | moved %.3f (%.3f %.3f %.3f) to (%.2f %.2f %.2f) | view %+.1f ms gap %.1f ms | seq %d/%d gait %d gf %.2f->%.2f\n",
    time, GaitLogName(gait.host_id), GaitLogName(player), reason,
    stats.legs_before, params.gaityaw, params.angles[1], twist, turn,
    stats.frames, stats.min_dt * 1000.0f, stats.max_dt * 1000.0f, stats.walking_frames, long_frames, stats.max_speed,
    moved, stats.delta.x, stats.delta.y, stats.delta.z, end.x, end.y, end.z,
    processor.view_past_newest[player] * 1000.0f, packet_gap * 1000.0f, params.sequence, params.render_sequence, params.gaitsequence, stats.gaitframe_before, params.gaitframe);

  GaitLogWrite(text, console);
}

// hbf_mark [label] (client console command, with hbf_gait_log on): marks the moment the viewer sees a wrong hitbox,
// the next update of every player he sees is logged with MARK. hitbox_vis sends it with the label hitb, desync or
// sync
void ClientCommandPre(edict_t* pEntity)
{
  if (!phf_gait_log->value || strcmp(CMD_ARGV(0), "hbf_mark"))
    RETURN_META(MRES_IGNORED);

  const int host_id = ENTINDEX(pEntity) - 1;

  if (host_id >= 0 && host_id < 32)
  {
    auto& processor = PlayerAnimProcessor[host_id];

    for (auto& mark : processor.gait_mark)
      mark = true;

    snprintf(processor.gait_mark_label, sizeof(processor.gait_mark_label), "%s", CMD_ARGC() > 1 ? CMD_ARGV(1) : "");

    char text[160];
    snprintf(text, sizeof(text), "[HBF %.3f] \"%s\": hbf_mark%s%s\n", gpGlobals->time, STRING(pEntity->v.netname),
      processor.gait_mark_label[0] ? " " : "", processor.gait_mark_label);
    GaitLogWrite(text, true);
  }

  RETURN_META(MRES_SUPERCEDE);
}

// the gait as the client saw it: one step per client frame of the host, origin and yaw moved evenly across them
void StudioEstimateGaitClientFrames(player_anim_params_s& params, const gait_frames_s& gait)
{
  float total = 0;

  for (size_t i = 0; i < gait.count; i++)
    total += clamp<float>(gait.frames[i], 0.0f, 1.0f);

  // no new client frames for this player: nothing was rendered, nothing changes
  if (total <= 0)
  {
    params.m_flGaitMovement = 0;
    return;
  }
  const Vector start = params.m_prevgaitorigin;
  const Vector delta = params.origin - start;
  const float end_yaw = params.angles[1];
  float yaw_delta = 0;

  if (gait.has_prev_yaw)
  {
    yaw_delta = fmod(end_yaw - gait.prev_yaw, 360.0f);

    if (yaw_delta < -180)
      yaw_delta += 360;

    else if (yaw_delta > 180)
      yaw_delta -= 360;
  }
  const float start_yaw = end_yaw - yaw_delta;
  float elapsed = 0;
  float movement = 0;
  gait_log_stats_s stats{ params.gaityaw, params.m_flYawModifier, start, delta, 0, 0, 0, 1.0f, 0.0f, 0.0f, params.gaitframe };

  for (size_t i = 0; i < gait.count; i++)
  {
    const float dt = clamp<float>(gait.frames[i], 0.0f, 1.0f);

    if (dt <= 0)
      continue;

    elapsed += dt;

    const float frac = elapsed / total;
    const float yaw = gait.points ? gait.yaws[i] : start_yaw + yaw_delta * frac;
    const Vector point = gait.points ? gait.points[i] : start + delta * frac;

    if (gait.sequences)
      params.render_sequence = gait.sequences[i];

    stats.frames++;
    stats.min_dt = std::min(stats.min_dt, dt);
    stats.max_dt = std::max(stats.max_dt, dt);
    stats.max_speed = std::max(stats.max_speed, (point - params.m_prevgaitorigin).Length() / dt);

    if (dt >= 0.25f)
      stats.long_frames++;

    movement = GaitStep(params, point, yaw, dt, gait.likely ? clamp<float>(gait.likely[i], 0.0f, 1.0f) : dt);

    if (movement)
      stats.walking_frames++;

    GaitReverse(params, yaw, movement);

    if (gait.seqdesc)
      GaitAdvanceFrame(params, gait.seqdesc, movement, dt);
  }
  params.m_flGaitMovement = movement; // the client keeps the movement of its last frame

  if (phf_gait_log->value)
    GaitLogUpdate(params, gait, stats);
}

void StudioEstimateGait(player_anim_params_s& params)
{
  if (g_gait_frames)
  {
    StudioEstimateGaitClientFrames(params, *g_gait_frames);
    return;
  }
  float dt;

  dt = params.m_clTime - params.m_clOldTime;

  //dt = 0.01;
  if (dt < 0)
    dt = 0;

  else if (dt > 1.0)
    dt = 1;

  if (dt == 0)
  {
    params.m_flGaitMovement = 0;
    return;
  }
  params.m_flGaitMovement = GaitStep(params, params.origin, params.angles[1], dt, dt);
}

void StudioPlayerBlend(int* pBlend, float* pPitch)
{
  // calc up/down pointing
  float range = float(int64(*pPitch * 3.0f));

  *pBlend = range;

  if (range <= -45.0f)
  {
    *pBlend = 255;
    *pPitch = 0;
  }
  else if (range >= 45.0f)
  {
    *pBlend = 0;
    *pPitch = 0;
  }
  else
  {
    *pBlend = int64((45.0f - range) * (255.0f / 90.0f));
    *pPitch = 0;
  }
}

void CalculatePitchBlend(player_anim_params_s& params)
{
  int iBlend;

  StudioPlayerBlend(&iBlend, &params.angles.x);

  params.blending[1] = iBlend;
  params.prevblending[1] = params.blending[1];
  params.prevseqblending[1] = params.blending[1];

}

void CalculateYawBlend(player_anim_params_s& params)
{
#if 0
  static int test = 0;
  if (params.sequence > 100)
  {
    test = 0;
  }

  if (test < 50)
  {
    UTIL_ServerPrint("PRE %f %f %f %f %f\n", params.angles[1], params.gaityaw, params.origin[0], params.origin[1], params.origin[2]);
  }
#endif
  StudioEstimateGait(params);
  GaitReverse(params, params.angles[1], params.m_flGaitMovement);

  // calc side to side turning
  float flYaw = fmod(params.angles[1] - params.gaityaw, 360.0f);

  if (flYaw < -180)
    flYaw += 360;

  else if (flYaw > 180)
    flYaw -= 360;

  float blend_yaw = (flYaw / 90.0) * 128.0 + 127.0;
  blend_yaw = clamp<float>(blend_yaw, 0.0f, 255.0f);
  blend_yaw = 255.0 - blend_yaw;

  params.blending[0] = (int)(blend_yaw);
  params.prevblending[0] = params.blending[0];
  params.prevseqblending[0] = params.blending[0];
  params.angles[1] = params.gaityaw;

  if (params.angles[1] < 0)
    params.angles[1] += 360;

#if 0
  if (++test < 50)
  {
    UTIL_ServerPrint("POS %f %f\n", params.angles[1], params.gaityaw);
  }
#endif
}

/*
====================
StudioPlayerBlend
====================
*/
void HL_StudioPlayerBlend(mstudioseqdesc_t* pseqdesc, int* pBlend, float* pPitch)
{
  // calc up/down pointing
  *pBlend = (*pPitch * 3.0f);

  if (*pBlend < pseqdesc->blendstart[0])
  {
    *pPitch -= pseqdesc->blendstart[0] / 3.0f;
    *pBlend = 0;
  }
  else if (*pBlend > pseqdesc->blendend[0])
  {
    *pPitch -= pseqdesc->blendend[0] / 3.0f;
    *pBlend = 255;
  }
  else
  {
    if (pseqdesc->blendend[0] - pseqdesc->blendstart[0] < 0.1f) // catch qc error
      *pBlend = 127;
    else *pBlend = 255 * (*pBlend - pseqdesc->blendstart[0]) / (pseqdesc->blendend[0] - pseqdesc->blendstart[0]);
    *pPitch = 0.0f;
  }
}

/*
====================
StudioEstimateGait
====================
*/
void HL_StudioEstimateGait(player_anim_params_s& params)
{
  vec3_t	est_velocity;
  float dt = params.m_clTime - params.m_clOldTime;

  if (dt < 0.0)
    dt = 0;

  else if (dt > 1.0)
    dt = 1;


  VectorSubtract(params.origin, params.m_prevgaitorigin, est_velocity);
  VectorCopy(params.origin, params.m_prevgaitorigin);
  params.m_flGaitMovement = (est_velocity).Length();

  if (dt <= 0.0f || params.m_flGaitMovement / dt < 5.0f)
  {
    params.m_flGaitMovement = 0.0f;
    est_velocity[0] = 0.0f;
    est_velocity[1] = 0.0f;
  }

  if (est_velocity[1] == 0.0f && est_velocity[0] == 0.0f)
  {
    float	flYawDiff = params.angles[1] - params.gaityaw;

    flYawDiff = flYawDiff - (int)(flYawDiff / 360) * 360;
    if (flYawDiff > 180.0f) flYawDiff -= 360.0f;
    if (flYawDiff < -180.0f) flYawDiff += 360.0f;

    if (dt < 0.25f)
      flYawDiff *= dt * 4.0f;
    else flYawDiff *= dt;

    params.gaityaw += flYawDiff;
    params.gaityaw = params.gaityaw - (int)(params.gaityaw / 360) * 360;

    params.m_flGaitMovement = 0.0f;
  }
  else
  {
    params.gaityaw = (atan2(est_velocity[1], est_velocity[0]) * 180 / M_PI);
    if (params.gaityaw > 180.0f) params.gaityaw = 180.0f;
    if (params.gaityaw < -180.0f) params.gaityaw = -180.0f;
  }

}

/*
====================
StudioProcessGait
====================
*/
void HL_StudioProcessGait(player_anim_params_s& params)
{
  mstudioseqdesc_t* pseqdesc;
  int		iBlend{};
  float		flYaw; // view direction relative to movement

  auto ent = INDEXENT(params.playerId);
  if (!ent)
  {
    return;
  }


  g_pstudiohdr = (studiohdr_t*)GET_MODEL_PTR(ent);

  if (!g_pstudiohdr)
    return;

  pseqdesc = (mstudioseqdesc_t*)((byte*)g_pstudiohdr + g_pstudiohdr->seqindex) + params.sequence;

  if (params.sequence >= g_pstudiohdr->numseq)
    params.sequence = 0;

  float dt = params.m_clTime - params.m_clOldTime;

  if (dt < 0.0)
    dt = 0;

  else if (dt > 1.0)
    dt = 1;

  pseqdesc = (mstudioseqdesc_t*)((byte*)g_pstudiohdr + g_pstudiohdr->seqindex) + params.sequence;

  HL_StudioPlayerBlend(pseqdesc, &iBlend, &params.angles[0]);
  params.blending[0] = iBlend;
  params.prevblending[0] = params.blending[0];
  params.prevseqblending[0] = params.blending[0];
  HL_StudioEstimateGait(params);

  // calc side to side turning
  flYaw = params.angles[1] - params.gaityaw;
  flYaw = flYaw - (int)(flYaw / 360) * 360;
  if (flYaw < -180.0f) flYaw = flYaw + 360.0f;
  if (flYaw > 180.0f) flYaw = flYaw - 360.0f;

  if (flYaw > 120.0f)
  {
    params.gaityaw = params.gaityaw - 180.0f;
    params.m_flGaitMovement = -params.m_flGaitMovement;
    flYaw = flYaw - 180.0f;
  }
  else if (flYaw < -120.0f)
  {
    params.gaityaw = params.gaityaw + 180.0f;
    params.m_flGaitMovement = -params.m_flGaitMovement;
    flYaw = flYaw + 180.0f;
  }

  // adjust torso
  params.controller[0] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
  params.controller[1] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
  params.controller[2] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
  params.controller[3] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
  params.prevcontroller[0] = params.controller[0];
  params.prevcontroller[1] = params.controller[1];
  params.prevcontroller[2] = params.controller[2];
  params.prevcontroller[3] = params.controller[3];

  params.angles[1] = params.gaityaw;
  if (params.angles[1] < -0) params.angles[1] += 360.0f;

  if (params.gaitsequence >= g_pstudiohdr->numseq)
    params.gaitsequence = 0;

  pseqdesc = (mstudioseqdesc_t*)((byte*)g_pstudiohdr + g_pstudiohdr->seqindex) + params.gaitsequence;

  // calc gait frame
  if (pseqdesc->linearmovement[0] > 0)
    params.gaitframe += (params.m_flGaitMovement / pseqdesc->linearmovement[0]) * pseqdesc->numframes;
  else params.gaitframe += pseqdesc->fps * dt;

  // do modulo
  params.gaitframe = params.gaitframe - (int)(params.gaitframe / pseqdesc->numframes) * pseqdesc->numframes;
  if (params.gaitframe < 0) params.gaitframe += pseqdesc->numframes;
}


void StudioProcessGait(player_anim_params_s& params)
{
  mstudioseqdesc_t* pseqdesc = nullptr;
  float dt = params.m_clTime - params.m_clOldTime;

  if (dt < 0.f)
    dt = 0;

  else if (dt > 1.f)
    dt = 1.f;

  auto ent = INDEXENT(params.playerId);
  studiohdr_t* pstudiohdr = ent ? (studiohdr_t*)GET_MODEL_PTR(ent) : nullptr;

  if (pstudiohdr)
    pseqdesc = (mstudioseqdesc_t*)((byte*)pstudiohdr + pstudiohdr->seqindex) + params.gaitsequence;

  // with client frames the gait frame advances per frame inside the estimation
  if (g_gait_frames)
    g_gait_frames->seqdesc = pseqdesc;

  CalculateYawBlend(params);
  CalculatePitchBlend(params);

  if (!pseqdesc || g_gait_frames)
    return;

  GaitAdvanceFrame(params, pseqdesc, params.m_flGaitMovement, dt);
}

void NormalizeAngles(vec3_t& angles)
{
  int i;
  // Normalize angles
  for (i = 0; i < 3; i++)
  {
    if (angles[i] > 180.0)
    {
      angles[i] -= 360.0;
    }
    else if (angles[i] < -180.0)
    {
      angles[i] += 360.0;
    }
  }
}

void InterpolateAngles(vec3_t start, vec3_t end, vec3_t& output, float frac)
{
  int i;
  float ang1, ang2;
  float d;

  NormalizeAngles(start);
  NormalizeAngles(end);

  for (i = 0; i < 3; i++)
  {
    ang1 = start[i];
    ang2 = end[i];

    d = ang2 - ang1;
    if (d > 180)
    {
      d -= 360;
    }
    else if (d < -180)
    {
      d += 360;
    }

    output[i] = ang1 + d * frac;
  }

  NormalizeAngles(output);
}

void UpdateClientAnimParams(int id, int host_id, player_anim_params_s& params)
{
  params.playerId = id + 1;

  auto _host_client = api->GetClient(host_id);

  //params.m_prevgaitorigin = params.origin;
  //params.prevangles = params.angles;

  //}
  if (g_eGameType == GT_CStrike || g_eGameType == GT_CZero)
  {
    if (params.gaitsequence)
    {
      vec3_t save = params.angles;
      StudioProcessGait(params);
      params.final_angles = params.angles;
      params.final_angles[0] = -params.final_angles[0];
      params.angles = save;
    }
    else
    {
      params.controller[0] = 127;
      params.controller[1] = 127;
      params.controller[2] = 127;
      params.controller[3] = 127;
      params.prevcontroller[0] = params.controller[0];
      params.prevcontroller[1] = params.controller[1];
      params.prevcontroller[2] = params.controller[2];
      params.prevcontroller[3] = params.controller[3];

      CalculatePitchBlend(params);
      CalculateYawBlend(params);
      params.final_angles = params.angles;
    }
    CS_StudioProcessParams(id, params);
  }
  else
  {

    if (params.gaitsequence)
    {
      vec3_t save = params.angles;
      HL_StudioProcessGait(params);
      params.angles[0] = -params.angles[0];
      params.final_angles = params.angles;
      params.angles = save;
    }
    else
    {
      params.controller[0] = 127;
      params.controller[1] = 127;
      params.controller[2] = 127;
      params.controller[3] = 127;
      params.prevcontroller[0] = params.controller[0];
      params.prevcontroller[1] = params.controller[1];
      params.prevcontroller[2] = params.controller[2];
      params.prevcontroller[3] = params.controller[3];
      params.final_angles = params.angles;
    }

    // the HL bone setup estimates the frame itself; the params keep the frame held for the sequence blend
    auto ent = INDEXENT(params.playerId);
    auto pstudiohdr = ent ? (studiohdr_t*)GET_MODEL_PTR(ent) : nullptr;

    if (pstudiohdr && params.sequence < pstudiohdr->numseq)
    {
      params.f = StudioEstimateFrame(params, (mstudioseqdesc_t*)((byte*)pstudiohdr + pstudiohdr->seqindex) + params.sequence);
      StudioHoldPrevFrame(params, pstudiohdr);
    }
  }

}

void PlayerPostThinkPost(edict_t* pEntity)
{
  nofind = 1;

  RETURN_META(MRES_IGNORED);
}


// hbf_respawn_restart: a player that just respawned stays out of the viewer's packets (see hide_respawned)
int	(AddToFullPackPre)(struct entity_state_s* state, int e, edict_t* ent, edict_t* host, int hostflags, int player, unsigned char* pSet)
{
  if (!player || ent == host)
  {
    RETURN_META_VALUE(MRES_IGNORED, 0);
  }
  const int host_id = ENTINDEX(host) - 1;
  const auto client = api->GetClient(host_id);
  const bool enabled = phf_hitbox_fix->value && phf_respawn_restart->value;

  if (PlayerAnimProcessor[host_id].hide_respawned(ENTINDEX(ent) - 1, enabled, ent->v.health > 0,
    client->netchan.outgoing_sequence, client->delta_sequence))
  {
    RETURN_META_VALUE(MRES_SUPERCEDE, 0);
  }
  RETURN_META_VALUE(MRES_IGNORED, 0);
}

int	(AddToFullPackPost)(struct entity_state_s* state, int e, edict_t* ent, edict_t* host, int hostflags, int player, unsigned char* pSet)
{
  int i;
  auto host_id = ENTINDEX(host) - 1;
  auto _host_client = api->GetClient(host_id);
  if (!player || ent == host)
  {
    RETURN_META_VALUE(MRES_IGNORED, 0);
  }
  auto id = ENTINDEX(ent) - 1;

  // the engine sends the player only if AddToFullPack returned 1
  const int sent = META_RESULT_STATUS >= MRES_OVERRIDE ? META_RESULT_OVERRIDE_RET(int) : META_RESULT_ORIG_RET(int);
  auto& processor = PlayerAnimProcessor[host_id];
  const bool hidden = processor.respawn_hidden_from[id] != 0;
  const float tie_turn = processor.tie_turn[id];
  processor.add_history(id, _host_client->netchan.outgoing_sequence, _host_client->delta_sequence, state,
    sent != 0 && !hidden, phf_hitbox_fix->value && phf_gait_tie->value);

  // hbf_gait_log: the yaw this viewer gets is turned off 120 degrees to the step, or no longer
  if (phf_gait_log->value && processor.tie_turn[id] != tie_turn)
  {
    char text[192];
    snprintf(text, sizeof(text), "[%.3f] %s>%s tie turn %+.2f -> %+.2f, yaw %.2f step %.2f way %.2f\n", gpGlobals->time,
      GaitLogName(host_id), GaitLogName(id), tie_turn, processor.tie_turn[id], processor.tie_turn_yaw[id], processor.tie_step[id],
      processor.tie_way[id]);
    GaitLogWrite(text, false);
  }

  RETURN_META_VALUE(MRES_IGNORED, 0);
}

static bool Init = false;


int (*Server_GetBlendingInterfaceOrig)(int version, struct sv_blending_interface_s** ppinterface, struct engine_studio_api_s* pstudio, float* rotationmatrix, float* bonetransform);
int Server_GetBlendingInterface(int version, struct sv_blending_interface_s** ppinterface, struct engine_studio_api_s* pstudio, float* rotationmatrix, float* bonetransform)
{
  orig_ppinterface = ppinterface;
  if (Server_GetBlendingInterfaceHook)
    subhook_remove(Server_GetBlendingInterfaceHook);
  if (Server_GetBlendingInterfaceOrig)
    Server_GetBlendingInterfaceOrig(version, ppinterface, pstudio, rotationmatrix, bonetransform);
  orig_interface = **ppinterface;
  if (Server_GetBlendingInterfaceHook)
    subhook_install(Server_GetBlendingInterfaceHook);
  if (version != SV_BLENDING_INTERFACE_VERSION)
    return 0;

  if (g_eGameType == GT_CStrike || g_eGameType == GT_CZero)
    (*ppinterface)->SV_StudioSetupBones = decltype((*ppinterface)->SV_StudioSetupBones)(CS_StudioSetupBones);
  else
    (*ppinterface)->SV_StudioSetupBones = decltype((*ppinterface)->SV_StudioSetupBones)(HL_StudioSetupBones);


  IEngineStudio.Mem_Calloc = pstudio->Mem_Calloc;
  IEngineStudio.Cache_Check = pstudio->Cache_Check;
  IEngineStudio.LoadCacheFile = pstudio->LoadCacheFile;
  IEngineStudio.Mod_Extradata = ((struct server_studio_api_s*)pstudio)->Mod_Extradata;

  g_pRotationMatrix = (float(*)[3][4])rotationmatrix;
  g_pBoneTransform = (float(*)[128][3][4])bonetransform;

  return 1;
}

void NormalizePath(char* path)
{
  for (char* cp = path; *cp; cp++) {
    if (isupper(*cp))
      *cp = tolower(*cp);

    if (*cp == '\\')
      *cp = '/';
  }
}

void HF_Exec_Config()
{
  if (!g_ExecConfigCmd[0]) {
    return;
  }

  g_engfuncs.pfnServerCommand(g_ExecConfigCmd);
  g_engfuncs.pfnServerExecute();
}

bool HF_Init_Config()
{
  const char* pszGameDir = GET_GAME_INFO(PLID, GINFO_GAMEDIR);
  const char* pszPluginDir = GET_PLUGIN_PATH(PLID);

  char szRelativePath[MAX_PATH];
  strncpy(szRelativePath, &pszPluginDir[strlen(pszGameDir) + 1], sizeof(szRelativePath) - 1);
  szRelativePath[sizeof(szRelativePath) - 1] = '\0';
  NormalizePath(szRelativePath);

  char* pos = strrchr(szRelativePath, '/');
  if (pos) {
    *(pos + 1) = '\0';
  }

  snprintf(g_ExecConfigCmd, sizeof(g_ExecConfigCmd), "exec \"%s%s\"\n", szRelativePath, CFG_FILE);

  // hbf_gait_log writes next to the plugin
  snprintf(g_GaitLogPath, sizeof(g_GaitLogPath), "%s", pszPluginDir);

  char* slash = strrchr(g_GaitLogPath, '/');
  char* backslash = strrchr(g_GaitLogPath, '\\');

  if (!slash || (backslash && backslash > slash))
    slash = backslash;

  char* name = slash ? slash + 1 : g_GaitLogPath;
  snprintf(name, sizeof(g_GaitLogPath) - (name - g_GaitLogPath), "hbf_gait.log");
  return true;
}

#if defined(__linux__) || defined(__APPLE__)
void* dlsym_hook(void* __restrict __handle,
  const char* __restrict __name)
{
  subhook_remove(dlsymHook);
  auto ret = dlsym(__handle, __name);
  if (__name && !strcmp(__name, "Server_GetBlendingInterface"))
  {
    ret = (void*)Server_GetBlendingInterface;
  }
  else
  {
    subhook_install(dlsymHook);
  }

  return ret;
}

#else

FARPROC WINAPI GetProcAddressHooked(
  _In_ HMODULE hModule,
  _In_ LPCSTR lpProcName)
{
  subhook_remove(GetProcAddressHook);
  auto ret = GetProcAddress(hModule, lpProcName);
  if (lpProcName && !strcmp(lpProcName, "Server_GetBlendingInterface"))
  {
    ret = (FARPROC)Server_GetBlendingInterface;
  }
  else
  {
    subhook_install(GetProcAddressHook);
  }

  return ret;
}
#endif

void (SendDebugInfo)(size_t player_index);
void StartFramePost()
{
  if (!phf_debug->value)
    RETURN_META(MRES_IGNORED);

  for (int i = 0; i < api->GetMaxClients(); i++)
  {
    SendDebugInfo(i);
  }

  RETURN_META(MRES_IGNORED);
}
// hbf_debug: seconds the engine charges a channel per sent byte (Netchan_Transmit)
double DebugRateCost(const netchan_t& chan)
{
  const float lan_rate = CVAR_GET_FLOAT("sv_lan_rate");
  if (CVAR_GET_FLOAT("sv_lan") != 0.0f && lan_rate > 1000.0f)
    return 1.0 / lan_rate;
  return 1.0 / chan.rate;
}
void (SendDebugInfo)(size_t player_index)
{
  auto host_plr = api->GetClient(player_index);

  if (!host_plr->fully_connected)
    return;

  if (host_plr->fakeclient)
    return;

  auto& processor = PlayerAnimProcessor[player_index];
  auto& chan = host_plr->netchan;

  // the packet with the debug data is sent: its bytes come off the rate, so the game packets keep their pace
  if (processor.debug_bytes && processor.debug_packet != uint32_t(chan.outgoing_sequence))
  {
    chan.cleartime -= processor.debug_bytes * DebugRateCost(chan);
    processor.debug_bytes = 0;
  }

  if (gpGlobals->frametime + api->GetRealTime() < host_plr->next_messagetime)
    return;

  if (!processor.can_debug)
    return;

  // the previous debug data still waits in the datagram (the packet was not sent yet, e.g. choke)
  if (processor.debug_packet == uint32_t(chan.outgoing_sequence))
    return;

  // a packet that resends reliable data must fit 1400 bytes, or the engine drops its unreliable part with the world update
  if (chan.incoming_acknowledged > chan.last_reliable_sequence && chan.incoming_reliable_acknowledged != chan.reliable_sequence)
    return;

  const bool full_info = phf_debug->value == 2;

  const edict_t* host = host_plr->edict;
  const Vector eye = host->v.origin + host->v.view_ofs;
  const float pitch = host->v.v_angle[0] * float(M_PI / 180), yaw = host->v.v_angle[1] * float(M_PI / 180);
  const Vector forward(cosf(pitch) * cosf(yaw), cosf(pitch) * sinf(yaw), -sinf(pitch));

  struct DebugPlayer
  {
    int id;
    float aim; // cosine of the angle between the crosshair and the player
    size_t num_bones;
  };
  std::vector<DebugPlayer> players;
  static float bones[MAX_CLIENTS][MAXSTUDIOBONES][3][4]; // per player: the bones its hitboxes hang on, the rest zero

  for (int i = 0; i < api->GetMaxClients(); i++)
  {
    auto dst_plr = api->GetClient(i);

    // hitbox_vis draws the players the client renders: the ones its latest packet carried
    if (i == int(player_index) || !dst_plr || !dst_plr->active || !processor.last_sent[i])
      continue;

    const Vector dir = dst_plr->edict->v.origin - eye;
    const float dist = dir.Length();
    players.push_back({ i, dist > 0 ? DotProduct(dir, forward) / dist : 1.0f, 0 });

    if (!full_info)
      continue;

    if (!MDLL_AllowLagCompensation() || sv_unlag->value == 0.0f || !host_plr->lw || !host_plr->lc)
    {
      nofind = 1;
    }
    else
    {
      nofind = 0;
    }

    // the bones as this client's lag compensation sees the player
    auto model = api->GetModel(dst_plr->edict->v.modelindex);
    const auto saved_params = player_params[i];
    player_params[i] = processor.processed_params[i];

    (*orig_ppinterface)->SV_StudioSetupBones(
      model,
      dst_plr->edict->v.frame,
      dst_plr->edict->v.sequence,
      dst_plr->edict->v.angles,
      dst_plr->edict->v.origin,
      dst_plr->edict->v.controller,
      dst_plr->edict->v.blending,
      -1,
      dst_plr->edict);

    player_params[i] = saved_params;
    nofind = 1;

    // hitbox_vis reads only the hitbox bones and skips hitbox 20 (shield): the other bones go as zeros, which compress to nearly nothing
    auto pstudiohdr = (studiohdr_t*)IEngineStudio.Mod_Extradata(model);
    auto pbbox = (mstudiobbox_t*)((byte*)pstudiohdr + pstudiohdr->hitboxindex);
    memset(bones[i], 0, sizeof(bones[i]));
    for (int hitbox = 0; hitbox < pstudiohdr->numhitboxes; hitbox++)
    {
      const int bone = pbbox[hitbox].bone;
      if (hitbox == 20 || bone < 0 || bone >= pstudiohdr->numbones || bone >= MAXSTUDIOBONES)
        continue;

      memcpy(bones[i][bone], (*g_pBoneTransform)[bone], sizeof(bones[i][bone]));
      players.back().num_bones = std::max(players.back().num_bones, size_t(bone + 1));
    }
  }

  if (players.empty())
    return;

  // the data rides in the regular packet: a packet of its own took a sequence number, so the client saw
  // every second update empty (jerky interpolation) and the server took the ping from a frame it never sent
  constexpr int k_MaxDatagram = 2000; // the datagram with the debug data: the rest of the 4000 byte packet stays for the world update
  constexpr unsigned char k_SvcTimescale = 55; // engine message unused outside HLTV, hitbox_vis reads it
  auto& datagram = host_plr->datagram;

  // the players nearest the crosshair keep their data; the ones that do not fit go zeroed, so hitbox_vis shows no hitbox for them instead of an old one
  std::sort(players.begin(), players.end(), [](const DebugPlayer& a, const DebugPlayer& b) { return a.aim > b.aim; });
  static float no_bones[MAXSTUDIOBONES][3][4]{};
  std::vector<char> output;
  uint32_t output_size = 0;
  int message_size = 0;

  for (size_t kept = players.size();; kept--)
  {
    CUtlBuffer buffer;
    // version 2: with the pose the bones were set up from (shared.h)
    buffer.PutChar(0x2);
    for (size_t n = 0; n < players.size(); n++)
    {
      const auto& player = players[n];
      if (n < kept)
      {
        processor.processed_params[player.id].pack_params(player.id, buffer, &bones[player.id], player.num_bones);
      }
      else
      {
        player_anim_params_s no_params{};
        no_params.pack_params(player.id, buffer, &no_bones, player.num_bones);
      }
    }
    // End of players loop
    buffer.PutUnsignedChar(0xff);

    output.resize(LZ4_compressBound(buffer.TellPut()));
    output_size = LZ4_compress_fast(static_cast<const char*>(buffer.Base()), output.data(), buffer.TellPut(), output.size(), 1);
    message_size = 1 + 1 + sizeof(output_size) + output_size;

    if (output_size && datagram.cursize + message_size <= k_MaxDatagram)
      break;

    if (!kept)
      return;
  }

  byte* out = datagram.data + datagram.cursize;
  out[0] = k_SvcTimescale;
  out[1] = 0xff;
  memcpy(out + 2, &output_size, sizeof(output_size));
  memcpy(out + 2 + sizeof(output_size), output.data(), output_size);
  datagram.cursize += message_size;
  processor.debug_packet = chan.outgoing_sequence;
  processor.debug_bytes = message_size;
}
void C_ServerActivate(edict_t* pEdictList, int edictCount, int clientMax)
{
  RETURN_META(MRES_IGNORED);
}

bool OnMetaAttach()
{

  if (Init)
  {
    return Init;
  }
  api = std::make_unique<rehlds_api>();
  if (!api->Init())
  {
    if (g_RehldsApi)
    {
      UTIL_ServerPrint("Hitbox fixer is not compatible with your ReHLDS version. Hitbox Fixer needs at least 3.10 version.");
      return false;
    }
    api = std::make_unique<hlds_api>();
    if (!api->Init())
    {
      UTIL_ServerPrint("Hitbox fixer is not compatible with your HLDS version. Create issue on github [https://github.com/Garey27/hitbox_fixer].");
      return false;
    }
  }

  sv_unlag = g_engfuncs.pfnCVarGetPointer("sv_unlag");
  sv_maxunlag = g_engfuncs.pfnCVarGetPointer("sv_maxunlag");
  sv_unlagpush = g_engfuncs.pfnCVarGetPointer("sv_unlagpush");


  CVAR_REGISTER(&hf_hitbox_fix);
  CVAR_REGISTER(&hf_debug);
  CVAR_REGISTER(&hf_gait_clientframes);
  CVAR_REGISTER(&hf_anim_drawn);
  CVAR_REGISTER(&hf_lerp_shift);
  CVAR_REGISTER(&hf_lerp_packet);
  CVAR_REGISTER(&hf_view_clock);
  CVAR_REGISTER(&hf_gait_log);
  CVAR_REGISTER(&hf_respawn_restart);
  CVAR_REGISTER(&hf_gait_tie);

  phf_hitbox_fix = CVAR_GET_POINTER(hf_hitbox_fix.name);
  phf_debug = CVAR_GET_POINTER(hf_debug.name);
  phf_gait_clientframes = CVAR_GET_POINTER(hf_gait_clientframes.name);
  phf_anim_drawn = CVAR_GET_POINTER(hf_anim_drawn.name);
  phf_lerp_shift = CVAR_GET_POINTER(hf_lerp_shift.name);
  phf_lerp_packet = CVAR_GET_POINTER(hf_lerp_packet.name);
  phf_view_clock = CVAR_GET_POINTER(hf_view_clock.name);
  phf_gait_log = CVAR_GET_POINTER(hf_gait_log.name);
  phf_respawn_restart = CVAR_GET_POINTER(hf_respawn_restart.name);
  phf_gait_tie = CVAR_GET_POINTER(hf_gait_tie.name);

  // client frame durations come from rehlds only, plain hlds keeps the old gait timing
  if (g_RehldsHookchains)
    g_RehldsHookchains->SV_EstablishTimeBase()->registerHook(SV_EstablishTimeBase_Hook);

  HF_Init_Config();
  HF_Exec_Config();

  char gameDir[512];
  GET_GAME_DIR(gameDir);
  char* a = gameDir;
  int i = 0;

  while (gameDir[i])
    if (gameDir[i++] == '/')
      a = &gameDir[i];

  std::string linux_game_library = "cs.so";
  std::string game_library = "mp.dll";

  if (g_eGameType == GT_Unitialized)
  {
    if (!strcmp(a, "valve"))
    {
      game_library = "hl.dll";
      linux_game_library = "hl.so";
      g_eGameType = GT_HL1;
    }
    else if (!strcmp(a, "ag"))
    {
      game_library = "ag.dll";
      linux_game_library = "ag.so";
      g_eGameType = GT_HL1;
    }
    else if (!strcmp(a, "firearms"))
    {
      game_library = "firearms.dll";
      linux_game_library = "fa_i386.so";
      g_eGameType = GT_HL1;
    }
    else if (!strcmp(a, "cstrike") || !strcmp(a, "cstrike_beta"))
    {
      g_eGameType = GT_CStrike;
    }
    else if (!strcmp(a, "czero"))
    {
      g_eGameType = GT_CZero;
    }
    else if (!strcmp(a, "czeror"))
    {
      g_eGameType = GT_CZeroRitual;
    }
    else if (!strcmp(a, "terror"))
    {
      g_eGameType = GT_TerrorStrike;
    }
    else if (!strcmp(a, "tfc"))
    {
      g_eGameType = GT_TFC;
    }
  }
  if (g_eGameType != GT_CZero && g_eGameType != GT_CStrike && g_eGameType != GT_HL1)
  {
    UTIL_ServerPrint("Hitbox fixer is not ready for your mod. (%s). Create issue on github [https://github.com/Garey27/hitbox_fixer] if you wanna see support for this game.", game_library.c_str());
    return false;
  }

  CDynPatcher game_p;

#if defined(__linux__) || defined(__APPLE__)
  game_p.Init(linux_game_library.c_str());
#else 
  game_p.Init(game_library.c_str());
#endif
  if (game_p.FindSymbol("Server_GetBlendingInterface", &Server_GetBlendingInterfaceOrig))
  {
    Server_GetBlendingInterfaceHook = subhook_new(
      (void*)Server_GetBlendingInterfaceOrig, (void*)Server_GetBlendingInterface, (subhook_flags_t)0);
    subhook_install(Server_GetBlendingInterfaceHook);
  }
  else
  {
#if defined(__linux__) || defined(__APPLE__)
    dlsymHook = subhook_new(
      (void*)dlsym, (void*)dlsym_hook, (subhook_flags_t)0);
    subhook_install(dlsymHook);
#else
    GetProcAddressHook = subhook_new(
      (void*)GetProcAddress, (void*)GetProcAddressHooked, (subhook_flags_t)0);
    subhook_install(GetProcAddressHook);
#endif
  }
  Init = true;
  return true;
}


void OnMetaDetach()
{
  if (g_RehldsHookchains)
    g_RehldsHookchains->SV_EstablishTimeBase()->unregisterHook(SV_EstablishTimeBase_Hook);

  if (g_GaitLogFile)
  {
    fclose(g_GaitLogFile);
    g_GaitLogFile = nullptr;
  }

  subhook_remove(Server_GetBlendingInterfaceHook);
  (*orig_ppinterface)->SV_StudioSetupBones = orig_interface.SV_StudioSetupBones;

}
