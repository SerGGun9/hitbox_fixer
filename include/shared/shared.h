#pragma once

struct player_anim_params_s
{
public:
	int playerId;
	int sequence;
	int prevgaitsequence;
	int gaitsequence;
	int m_nPlayerGaitSequences;

	double f;
	float frame;
	float prevframe;
	float gaitframe;
	float gaityaw;
	vec3_t origin;
	vec3_t final_angles;
	vec3_t angles;
	vec3_t m_prevgaitorigin;
	int prevsequence;
	float sequencetime;
	float animtime;
	double m_clTime;
	double m_clOldTime;
	double framerate;
	unsigned char prevblending[2];
	unsigned char prevseqblending[2];
	unsigned char prevcontroller[4];
	unsigned char controller[4];
	unsigned char blending[2];
	float m_flGaitMovement;
	float m_flYawModifier;
	int render_sequence; // sequence of the state the client draws now: its interpolation target, not the newest packet

	void pack_params(size_t player_index, CUtlBuffer& buffer, float (*bone_transform)[MAXSTUDIOBONES][3][4], size_t num_bones)
	{
		buffer.PutUnsignedChar(player_index);

		buffer.PutFloat(gaitframe);
		buffer.PutFloat(gaityaw);
		buffer.PutFloat(m_prevgaitorigin[0]);
		buffer.PutFloat(m_prevgaitorigin[1]);
		buffer.PutFloat(m_prevgaitorigin[2]);
		buffer.PutFloat(m_flGaitMovement);
		buffer.PutFloat(m_clTime);
		buffer.PutFloat(m_clOldTime);
		// version 2: what the bones were set up from, for hbf_vis.log
		buffer.PutShort(short(sequence));
		buffer.PutFloat(float(f));
		buffer.PutShort(short(prevsequence));
		buffer.PutFloat(prevframe);
		buffer.PutFloat(sequencetime);
		buffer.Put(blending, sizeof(blending));
		buffer.Put(controller, sizeof(controller));
		buffer.PutShort(short(gaitsequence));
		buffer.PutUnsignedInt(num_bones);
		if (num_bones)
		{
			buffer.Put(bone_transform, sizeof(float[3][4]) * num_bones);
		}

	}
	void unpack_params(CUtlBuffer& buffer, float (*bone_transform)[MAXSTUDIOBONES][3][4], size_t& num_bones, int version)
	{
		gaitframe = buffer.GetFloat();
		gaityaw = buffer.GetFloat();
		m_prevgaitorigin[0] = buffer.GetFloat();
		m_prevgaitorigin[1] = buffer.GetFloat();
		m_prevgaitorigin[2] = buffer.GetFloat();
		m_flGaitMovement = buffer.GetFloat();
		m_clTime = buffer.GetFloat();
		m_clOldTime = buffer.GetFloat();
		if (version >= 2)
		{
			sequence = buffer.GetShort();
			f = buffer.GetFloat();
			prevsequence = buffer.GetShort();
			prevframe = buffer.GetFloat();
			sequencetime = buffer.GetFloat();
			buffer.Get(blending, sizeof(blending));
			buffer.Get(controller, sizeof(controller));
			gaitsequence = buffer.GetShort();
		}
		num_bones = buffer.GetUnsignedInt();
		if (num_bones)
		{
      buffer.Get(bone_transform, sizeof(float[3][4]) * num_bones);			
		}
	}
};