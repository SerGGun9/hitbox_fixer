#pragma once

struct players_api
{
	virtual size_t GetMaxClients() = 0;
	virtual bool Init() = 0;
	virtual client_t* GetClient(size_t index) = 0;
	virtual model_t* GetModel(size_t model_index) = 0;	
	virtual double GetRealTime() = 0;
	// sv.time: the engine writes it into every packet it sends (svc_time)
	virtual double GetServerTime() = 0;
};

struct rehlds_api : players_api
{
	bool Init() override
	{
		// todo check for linux hw.so (LAN)
		return RehldsApi_Init();
	}
	client_t* GetClient(size_t index) override
	{
		return g_RehldsSvs->GetClient_t(index);
	}
	size_t GetMaxClients() override
	{
		return g_RehldsSvs->GetMaxClients();
	}
	model_t* GetModel(size_t model_index)
	{
		return g_RehldsApi->GetServerData()->GetModel(model_index);
	}
	double GetRealTime()
	{
		return g_RehldsFuncs->GetRealTime();
	}
	double GetServerTime()
	{
		return g_RehldsApi->GetServerData()->GetTime();
	}
};


struct hlds_api : players_api
{
	bool Init() override
	{
		CDynPatcher patcher;

#ifdef _WIN32
		if (GetModuleHandleA("hw.dll"))
		{
			patcher.Init("hw.dll");
		}
		else
		{
			patcher.Init("swds.dll");

		}
		
		svs = decltype(svs)(patcher.FindPatternIDA("A1 *? ? ? ? 83 C4 ? 85 C0 74 ? 68 ? ? ? ? E8 ? ? ? ? 83 C4 ? C3 8B 0D ? ? ? ?"));
		sv = decltype(sv)(patcher.FindPatternIDA("A1 *? ? ? ? 85 C0 74 ? DD ? ? ? ? ? A1 ? ? ? ?"));
		real_time =
			(double*)(patcher.FindPatternIDA("DD ? *? ? ? ? 8B 45 08 D9 ?"));
		

#elif __linux__
		patcher.Init("engine_i486.so");

		svs = decltype(svs)(patcher.FindPatternIDA("83 3D *? ? ? ? ? 0F 9F C0 89 04 24 E8 ? ? ? ? A1 ? ? ? ?"));
		sv = decltype(sv)(patcher.FindPatternIDA("A1 *? ? ? ? 85 C0 75 ? 83 C4 ? 5B 5E"));
#endif
		return svs != nullptr && sv != nullptr;
	};
	client_t* GetClient(size_t index) override
	{
		return &svs->clients[index];
	};
	size_t GetMaxClients() override
	{
		return svs->maxclients;
	};
	model_t* GetModel(size_t model_index)
	{
		return sv->models[model_index];
	}
	double GetRealTime()
	{
		if (real_time)
			return *real_time;

		else return 0.0;
	}
	double GetServerTime()
	{
		return sv->time;
	}

	inline static server_static_t *svs;
	inline static server_t* sv;
	inline static double* real_time = NULL;
};
extern std::unique_ptr<players_api> api;