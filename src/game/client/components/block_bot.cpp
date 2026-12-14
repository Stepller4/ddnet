// block_bot.cpp — Модуль бота для блока в настоящем клиенте DDNet
// Поддерживает:
//  1. Вход на любой сервер DDNet и ручное доведение до точки (WASD -> F6/F7)
//  2. Чат-команды от вас или тиммейтов: !follow, !spot, !block, !stop, !addmate <nick>, !delmate <nick>
//  3. Страх фриза (анти-фриз за 7 тиков + возврат хуком на безопасный потолок)
//  4. Блок ВСЕХ видимых противников, исключая тиммейтов (плюс разморозка тиммейтов хаммером)

#include <game/client/gameclient.h>
#include <game/client/components/controls.h>
#include <game/collision.h>
#include <game/mapitems.h>
#include <base/vmath.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

enum EBlockStrategy
{
	STRATEGY_AGGRESSIVE = 0,
	STRATEGY_EDGE_BAIT  = 1,
	STRATEGY_SURVIVAL   = 2,
	STRATEGY_DUMMY      = 3
};

struct SBlockBotState
{
	bool Enabled = false;                // Переключается кнопкой (например F6) или командой !block / !stop
	bool HasGuardSpot = false;           // Зафиксирована ли точка охраны (F7 или !spot)
	vec2 GuardSpot = vec2(0.0f, 0.0f);
	std::string FollowPlayerName;        // Если задано (!follow), бот идёт за этим игроком
	std::vector<std::string> Teammates = {
	"Stepller",
	"dderzoox",
	"nopro",
	"S_m_G"
	};

	static constexpr EBlockStrategy Strategy      = STRATEGY_AGGRESSIVE;
	static constexpr float HookRange              = 360.0f;
	static constexpr float FreezeAvoidRadius      = 60.0f;
	static constexpr int   PredictionTicks        = 5;
	static constexpr int   HammerAggression       = 75;
	static constexpr bool  AutoUnfreezeTeammates  = true;
	static constexpr int   ReactionDelayMs        = 20;
};

static SBlockBotState g_BlockBot;

static std::string ToLowerStr(std::string S)
{
	std::transform(S.begin(), S.end(), S.begin(), [](unsigned char c) { return (char)std::tolower(c); });
	return S;
}

static bool IsTeammate(const char *pName)
{
	if(!pName || !pName[0])
		return false;
	std::string Target = ToLowerStr(pName);
	for(const auto &Mate : g_BlockBot.Teammates)
	{
		if(!Mate.empty() && ToLowerStr(Mate) == Target)
			return true;
	}
	return false;
}

static bool IsFreezeTileAt(const CCollision *pCollision, vec2 Pos)
{
	int Index = pCollision->GetPureMapIndex(Pos);
	int Tile = pCollision->GetTileIndex(Index);
	return Tile == TILE_FREEZE || Tile == TILE_DFREEZE;
}

static vec2 PredictTeePos(const CCollision *pCollision, vec2 Pos, vec2 Vel, int Ticks)
{
	const float Gravity = 0.5f;
	for(int i = 0; i < Ticks; i++)
	{
		Vel.y = std::min(Vel.y + Gravity, 18.0f);
		vec2 NextX(Pos.x + Vel.x, Pos.y);
		if(!pCollision->CheckPoint(NextX))
			Pos.x = NextX.x;
		else
			Vel.x = 0.0f;

		vec2 NextY(Pos.x, Pos.y + Vel.y);
		if(!pCollision->CheckPoint(NextY))
			Pos.y = NextY.y;
		else
			Vel.y = 0.0f;
	}
	return Pos;
}

static bool FindNearestFreeze(const CCollision *pCollision, vec2 Origin, float Radius, vec2 &OutFreezePos, float &OutDist)
{
	OutDist = std::numeric_limits<float>::max();
	bool Found = false;
	for(float dy = -Radius; dy <= Radius; dy += 32.0f)
	{
		for(float dx = -Radius; dx <= Radius; dx += 32.0f)
		{
			vec2 Sample = Origin + vec2(dx, dy);
			if(IsFreezeTileAt(pCollision, Sample))
			{
				float d = distance(Origin, Sample);
				if(d < OutDist)
				{
					OutDist = d;
					OutFreezePos = Sample;
					Found = true;
				}
			}
		}
	}
	return Found;
}

static bool CanStepSafely(const CCollision *pCol, vec2 Pos, int Dir)
{
	vec2 ProbeAhead(Pos.x + Dir * 24.0f, Pos.y);
	if(IsFreezeTileAt(pCol, ProbeAhead))
		return false;
	vec2 ProbeFloor(Pos.x + Dir * 44.0f, Pos.y + 36.0f);
	vec2 Dummy;
	float Dist = 0.0f;
	if(FindNearestFreeze(pCol, ProbeFloor, SBlockBotState::FreezeAvoidRadius * 0.6f, Dummy, Dist))
		return Dist > 18.0f;
	return true;
}

static bool FindSafeAnchorHook(const CCollision *pCollision, vec2 Origin, float MaxRange, vec2 &OutHookPoint)
{
	float BestScore = -1e9f;
	bool Found = false;
	constexpr float kPi = 3.14159265f;
	for(int i = 0; i < 24; i++)
	{
		float Angle = -kPi + (2.0f * kPi * i) / 24.0f;
		if(std::sin(Angle) > 0.15f)
			continue;
		vec2 Dir(std::cos(Angle), std::sin(Angle));
		vec2 HitPos;
		int HitTile = pCollision->IntersectLine(Origin, Origin + Dir * MaxRange, &HitPos, nullptr);
		if(HitTile == TILE_SOLID)
		{
			float Dist = distance(Origin, HitPos);
			if(Dist < 42.0f)
				continue;
			vec2 Ignored;
			float FDist = 0.0f;
			if(FindNearestFreeze(pCollision, HitPos, 48.0f, Ignored, FDist) && FDist < 24.0f)
				continue;
			float Score = (-std::sin(Angle) * 120.0f) + (100.0f - std::abs(Dist - MaxRange * 0.55f) * 0.25f);
			if(Score > BestScore)
			{
				BestScore = Score;
				OutHookPoint = HitPos;
				Found = true;
			}
		}
	}
	return Found;
}

// Вызывайте из CChat::OnMessage при входящем сообщении, чтобы управлять ботом из игры
void HandleBlockBotChatCommand(CGameClient *pClient, int SenderClientId, const char *pMsg)
{
	if(!pMsg || pMsg[0] != '!')
		return;

	const char *pSenderName = (SenderClientId >= 0 && SenderClientId < MAX_CLIENTS)
		? pClient->m_aClients[SenderClientId].m_aName
		: "";
	bool IsOwnerOrMate = (SenderClientId == pClient->m_Snap.m_LocalClientId) || IsTeammate(pSenderName);
	if(!IsOwnerOrMate)
		return;

	std::string Cmd(pMsg);
	if(Cmd == "!stop")
	{
		g_BlockBot.Enabled = false;
		g_BlockBot.FollowPlayerName.clear();
	}
	else if(Cmd == "!block")
	{
		g_BlockBot.Enabled = true;
		g_BlockBot.FollowPlayerName.clear();
	}
	else if(Cmd == "!follow")
	{
		g_BlockBot.Enabled = true;
		g_BlockBot.FollowPlayerName = pSenderName;
	}
	else if(Cmd == "!spot")
	{
		int LocalId = pClient->m_Snap.m_LocalClientId;
		if(LocalId >= 0 && pClient->m_Snap.m_aCharacters[LocalId].m_Active)
		{
			const auto &Self = pClient->m_Snap.m_aCharacters[LocalId].m_Cur;
			g_BlockBot.GuardSpot = vec2((float)Self.m_X, (float)Self.m_Y);
			g_BlockBot.HasGuardSpot = true;
			g_BlockBot.Enabled = true;
			g_BlockBot.FollowPlayerName.clear();
		}
	}
	else if(Cmd.rfind("!addmate ", 0) == 0)
	{
		std::string Nick = Cmd.substr(9);
		if(!Nick.empty() && !IsTeammate(Nick.c_str()))
			g_BlockBot.Teammates.push_back(Nick);
	}
	else if(Cmd.rfind("!delmate ", 0) == 0)
	{
		std::string Nick = ToLowerStr(Cmd.substr(9));
		g_BlockBot.Teammates.erase(
			std::remove_if(g_BlockBot.Teammates.begin(), g_BlockBot.Teammates.end(),
				[&](const std::string &M) { return ToLowerStr(M) == Nick; }),
			g_BlockBot.Teammates.end());
	}
}

// Вызывайте из CControls::SnapInput(int *pData)
// Пока g_BlockBot.Enabled == false, вы полностью управляете Ти вручную (чтобы довести до точки)
void ApplyBlockBotInput(CGameClient *pClient, CNetObj_PlayerInput &Input, int Tick)
{
	if(!g_BlockBot.Enabled)
		return;

	int LocalId = pClient->m_Snap.m_LocalClientId;
	if(LocalId < 0 || !pClient->m_Snap.m_aCharacters[LocalId].m_Active)
		return;

	const CCollision *pCol = pClient->Collision();
	const CNetObj_Character &Self = pClient->m_Snap.m_aCharacters[LocalId].m_Cur;
	vec2 SelfPos((float)Self.m_X, (float)Self.m_Y);
	vec2 SelfVel(Self.m_VelX / 256.0f, Self.m_VelY / 256.0f);

	// 1. Жёсткий страх фриза: уклонение и возврат хуком
	vec2 FutureSelf = PredictTeePos(pCol, SelfPos, SelfVel, 7);
	vec2 DangerFreeze;
	float FreezeDist = 0.0f;
	if(FindNearestFreeze(pCol, FutureSelf, SBlockBotState::FreezeAvoidRadius, DangerFreeze, FreezeDist) &&
	   FreezeDist < SBlockBotState::FreezeAvoidRadius)
	{
		Input.m_Direction = (SelfPos.x >= DangerFreeze.x) ? 1 : -1;
		Input.m_Jump = (SelfVel.y > 0.5f || DangerFreeze.y > SelfPos.y - 12.0f) ? 1 : 0;
		vec2 Anchor;
		if(FindSafeAnchorHook(pCol, SelfPos, SBlockBotState::HookRange, Anchor))
		{
			vec2 Aim = Anchor - SelfPos;
			Input.m_TargetX = (int)Aim.x;
			Input.m_TargetY = (int)Aim.y;
			Input.m_Hook = 1;
		}
		return;
	}

	// 2. Режим следования за хозяином (!follow), чтобы довести бота до точки
	if(!g_BlockBot.FollowPlayerName.empty())
	{
		for(int i = 0; i < MAX_CLIENTS; i++)
		{
			if(i == LocalId || !pClient->m_Snap.m_aCharacters[i].m_Active)
				continue;
			if(ToLowerStr(pClient->m_aClients[i].m_aName) == ToLowerStr(g_BlockBot.FollowPlayerName))
			{
				vec2 LeaderPos((float)pClient->m_Snap.m_aCharacters[i].m_Cur.m_X, (float)pClient->m_Snap.m_aCharacters[i].m_Cur.m_Y);
				float d = distance(SelfPos, LeaderPos);
				if(d > 72.0f)
				{
					int Dir = (LeaderPos.x >= SelfPos.x) ? 1 : -1;
					if(CanStepSafely(pCol, SelfPos, Dir))
						Input.m_Direction = Dir;
					if(LeaderPos.y < SelfPos.y - 48.0f)
						Input.m_Jump = 1;
				}
				return;
			}
		}
	}

	// 3. Проверка замороженных тиммейтов (разморозка хаммером) + выбор лучшего видимого врага
	int TargetId = -1;
	float BestScore = -1e9f;

	for(int i = 0; i < MAX_CLIENTS; i++)
	{
		if(i == LocalId || !pClient->m_Snap.m_aCharacters[i].m_Active)
			continue;

		const char *pName = pClient->m_aClients[i].m_aName;
		const auto &Cand = pClient->m_Snap.m_aCharacters[i].m_Cur;
		vec2 CandPos((float)Cand.m_X, (float)Cand.m_Y);
		float d = distance(SelfPos, CandPos);

		if(IsTeammate(pName))
		{
			bool MateFrozen = pClient->m_aClients[i].m_FreezeEnd > 0;
			if(SBlockBotState::AutoUnfreezeTeammates && MateFrozen && d < 58.0f)
			{
				vec2 Aim = CandPos - SelfPos;
				Input.m_WantedWeapon = WEAPON_HAMMER + 1;
				Input.m_TargetX = (int)Aim.x;
				Input.m_TargetY = (int)Aim.y;
				Input.m_Fire = (Tick % 2 == 0) ? 1 : 0;
				return;
			}
			continue; // Тиммейтов никогда не блочим!
		}

		// Пропускаем уже замороженных врагов
		if(pClient->m_aClients[i].m_FreezeEnd > 0)
			continue;

		vec2 DummyHit;
		bool HasLOS = (pCol->IntersectLine(SelfPos, CandPos, &DummyHit, nullptr) == 0);
		float Score = -d + (HasLOS && d <= SBlockBotState::HookRange ? 600.0f : 0.0f);
		if(Self.m_HookedPlayer == i)
			Score += 10000.0f;

		if(Score > BestScore)
		{
			BestScore = Score;
			TargetId = i;
		}
	}

	// 4. Возврат к точке охраны (!spot), если враги далеко
	if(g_BlockBot.HasGuardSpot && (TargetId < 0 || distance(SelfPos, vec2((float)pClient->m_Snap.m_aCharacters[TargetId].m_Cur.m_X, (float)pClient->m_Snap.m_aCharacters[TargetId].m_Cur.m_Y)) > SBlockBotState::HookRange * 1.15f))
	{
		float SpotDist = distance(SelfPos, g_BlockBot.GuardSpot);
		if(SpotDist > 56.0f)
		{
			int Dir = (g_BlockBot.GuardSpot.x >= SelfPos.x) ? 1 : -1;
			if(CanStepSafely(pCol, SelfPos, Dir))
				Input.m_Direction = Dir;
			if(g_BlockBot.GuardSpot.y < SelfPos.y - 48.0f)
				Input.m_Jump = 1;
		}
		if(TargetId < 0)
			return;
	}

	if(TargetId < 0)
		return;

	const CNetObj_Character &Enemy = pClient->m_Snap.m_aCharacters[TargetId].m_Cur;
	vec2 EnemyPos((float)Enemy.m_X, (float)Enemy.m_Y);
	vec2 EnemyVel(Enemy.m_VelX / 256.0f, Enemy.m_VelY / 256.0f);
	vec2 PredEnemy = PredictTeePos(pCol, EnemyPos, EnemyVel, SBlockBotState::PredictionTicks);

	vec2 HitDummy;
	bool ClearLOS = (pCol->IntersectLine(SelfPos, PredEnemy, &HitDummy, nullptr) == 0);
	float DistToEnemy = distance(SelfPos, EnemyPos);

	// 5. Удержание на хуке и сброс в фриз хаммером
	if(Self.m_HookedPlayer == TargetId)
	{
		vec2 EnemyFreeze;
		float EFreezeDist = 0.0f;
		if(FindNearestFreeze(pCol, EnemyPos, 260.0f, EnemyFreeze, EFreezeDist))
		{
			int Dir = (EnemyFreeze.x >= EnemyPos.x) ? 1 : -1;
			if(CanStepSafely(pCol, SelfPos, Dir))
				Input.m_Direction = Dir;
			Input.m_Hook = 1;
			if(DistToEnemy < 58.0f && SBlockBotState::HammerAggression > 20)
			{
				vec2 Aim = EnemyFreeze - SelfPos;
				Input.m_WantedWeapon = WEAPON_HAMMER + 1;
				Input.m_TargetX = (int)Aim.x;
				Input.m_TargetY = (int)Aim.y;
				Input.m_Fire = (Tick % 2 == 0) ? 1 : 0;
				Input.m_Hook = 0;
			}
			return;
		}
	}

	// 6. Ближний хаммер-удар в сторону ближайшего фриза
	if(DistToEnemy < 56.0f && SBlockBotState::HammerAggression >= 35)
	{
		vec2 Aim = EnemyPos - SelfPos;
		Input.m_WantedWeapon = WEAPON_HAMMER + 1;
		Input.m_TargetX = (int)Aim.x;
		Input.m_TargetY = (int)Aim.y;
		Input.m_Fire = 1;
		return;
	}

	// 7. Хук любого видимого врага в радиусе
	int ReactionTicks = std::max(1, SBlockBotState::ReactionDelayMs / 20);
	if(ClearLOS && distance(SelfPos, PredEnemy) <= SBlockBotState::HookRange && (Tick % ReactionTicks == 0))
	{
		vec2 Aim = PredEnemy - SelfPos;
		Input.m_TargetX = (int)Aim.x;
		Input.m_TargetY = (int)Aim.y;
		Input.m_Hook = 1;
	}

	// 8. Преследование (если не привязан к !spot) с постоянной защитой от падения во фриз
	if(!g_BlockBot.HasGuardSpot && std::abs(EnemyPos.x - SelfPos.x) > 22.0f)
	{
		int CandDir = (EnemyPos.x > SelfPos.x) ? 1 : -1;
		if(CanStepSafely(pCol, SelfPos, CandDir))
			Input.m_Direction = CandDir;
	}
}
