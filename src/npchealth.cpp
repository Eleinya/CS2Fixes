/**
 * =============================================================================
 * CS2Fixes
 * Copyright (C) 2023-2026 Source2ZE
 * =============================================================================
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License, version 3.0, as published
 * by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

// Generic NPC/Boss health HUD.
//
// No per-map configuration is required: every tick it scans the map for
//   1) math_counter entities whose name looks like a health pool
//      (name contains health / hitpoint / _hp / hp_)
//   2) func_physbox / func_physbox_multiplayer / func_breakable entities whose
//      name looks like a health hitbox (name contains hitbox / health / hp /
//      boss / npc / monster) and whose m_iHealth is in a sane range
// Each player only sees entries whose entity origin is within
// npc_health_hud_range (default 2500) units of their pawn, and the rows are
// printed as "Name : value" on a custom_hud_layout instance, reusing the
// layout that CS2Fixes already ships for EntWatch (cs2fixes/entwatch_hud).

#include "npchealth.h"

#include "common.h"
#include "cs2fixes.h"
#include "ctimer.h"
#include "entity/cbaseentity.h"
#include "entity/ccsplayercontroller.h"
#include "entity/ccsplayerpawn.h"
#include "entity/cmathcounter.h"
#include "entity/customhudlayout.h"
#include "gamesystem.h"
#include "utils/entity.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "tier0/memdbgon.h"

CConVar<bool> g_cvarNpcHealthHud("npc_health_hud", FCVAR_NONE, "Whether to show the auto-detected NPC/Boss health HUD", true);
CConVar<int> g_cvarNpcHealthHudX("npc_health_hud_x", FCVAR_NONE, "NPC health HUD X position in percent (0-99)", 16, true, 0, true, 99);
CConVar<int> g_cvarNpcHealthHudY("npc_health_hud_y", FCVAR_NONE, "NPC health HUD Y position in percent (0-99)", 45, true, 0, true, 99);
CConVar<int> g_cvarNpcHealthHudRange("npc_health_hud_range", FCVAR_NONE, "Only show entities within this distance of the player (units); 0 shows all", 2500, true, 0, true, 100000);

namespace
{
	constexpr int NPC_HEALTH_HUD_MAX_ROWS = 10;
	constexpr float NPC_HEALTH_HUD_TICKRATE = 0.25f;

	// Layout resource already shipped by CS2Fixes (panorama/layout/custom_game/cs2fixes/entwatch_hud).
	// Each custom_hud_layout entity owns its own state, so reusing the layout does not clash with EntWatch's own HUD.
	constexpr const char* NPC_HEALTH_HUD_LAYOUT = "cs2fixes/entwatch_hud";

	CHandle<CCSCustomHudLayout> g_hNpcHealthHud;

	struct NpcHealthEntry_t
	{
		std::string sRawName;
		std::string sDisplayName;
		int iValue;
		Vector vecOrigin;
		bool bHasOrigin;
	};

	std::string ToLowerCopy(const std::string& s)
	{
		std::string sOut = s;
		for (char& c : sOut)
			c = (char)tolower((unsigned char)c);
		return sOut;
	}

	bool ContainsAny(const std::string& sLower, std::initializer_list<const char*> aPatterns)
	{
		for (const char* pszPattern : aPatterns)
		{
			if (sLower.find(pszPattern) != std::string::npos)
				return true;
		}
		return false;
	}

	// "Borov_01_hitbox&0000" -> "Borov 01", "Broodmother_Health_Counter" -> "Broodmother"
	std::string CleanupEntityName(const std::string& sRaw)
	{
		std::string s = sRaw;

		if (s.rfind("[PR#]", 0) == 0)
			s.erase(0, 5);

		// Strip runtime template suffixes like "&0000"
		size_t nAmp = s.rfind('&');
		if (nAmp != std::string::npos && nAmp + 1 < s.size())
		{
			bool bAllDigits = true;
			for (size_t i = nAmp + 1; i < s.size(); i++)
			{
				if (!isdigit((unsigned char)s[i]))
				{
					bAllDigits = false;
					break;
				}
			}
			if (bAllDigits)
				s.erase(nAmp);
		}

		static const char* s_Suffixes[] = {
			"_hitbox_init", "_hitbox", "_health_counter", "_hp_counter", "_health", "_hp", "_counter", "_hitpoints", "_hitpoint", "_healthbar", "_bar"
		};

		bool bStripped = true;
		while (bStripped)
		{
			bStripped = false;
			std::string sLower = ToLowerCopy(s);
			for (const char* pszSuffix : s_Suffixes)
			{
				size_t nSuffix = strlen(pszSuffix);
				if (s.size() > nSuffix && sLower.compare(s.size() - nSuffix, nSuffix, pszSuffix) == 0)
				{
					s.erase(s.size() - nSuffix);
					bStripped = true;
					break;
				}
			}
		}

		for (char& c : s)
		{
			if (c == '_')
				c = ' ';
		}

		size_t nStart = s.find_first_not_of(' ');
		if (nStart == std::string::npos)
			return sRaw;
		size_t nEnd = s.find_last_not_of(' ');
		return s.substr(nStart, nEnd - nStart + 1);
	}

	// Current absolute origin (follows parents, so hitboxes parented to a moving boss keep up).
	bool TryGetEntityOrigin(CBaseEntity* pEnt, Vector& vecOut)
	{
		if (!pEnt)
			return false;
		CBodyComponent* pBody = pEnt->m_CBodyComponent();
		if (!pBody)
			return false;
		CGameSceneNode* pNode = pBody->m_pSceneNode();
		if (!pNode)
			return false;
		vecOut = pNode->m_vecAbsOrigin();
		return true;
	}

	void AddEntry(std::vector<NpcHealthEntry_t>& vecEntries, const char* pszRawName, int iValue, bool bCounter, CBaseEntity* pEnt)
	{
		if (!pszRawName || !pszRawName[0])
			return;

		std::string sRaw = pszRawName;
		std::string sLower = ToLowerCopy(sRaw);

		// Skip helper / bookkeeping entities that are not actual health pools
		if (ContainsAny(sLower, { "extra", "addhealth", "tottal", "total", "damage", "maxhealth", "minhealth", "shield", "block", "fmb", "init" }))
			return;

		if (bCounter)
		{
			if (!ContainsAny(sLower, { "health", "hitpoint", "_hp", "hp_" }))
				return;
		}
		else
		{
			if (!ContainsAny(sLower, { "hitbox", "health", "hitpoint", "_hp", "boss", "npc", "monster" }))
				return;
		}

		if (iValue <= 0)
			return;

		for (const auto& existing : vecEntries)
		{
			if (existing.sRawName == sRaw)
				return;
		}

		NpcHealthEntry_t entry;
		entry.sRawName = sRaw;
		entry.sDisplayName = CleanupEntityName(sRaw);
		entry.iValue = iValue;
		entry.vecOrigin = Vector(0, 0, 0);
		entry.bHasOrigin = TryGetEntityOrigin(pEnt, entry.vecOrigin);
		vecEntries.push_back(entry);
	}

	void CollectEntries(std::vector<NpcHealthEntry_t>& vecEntries)
	{
		// 1) Health pools stored in math_counters (most entity-based bosses)
		for (CBaseEntity* pEnt = nullptr; (pEnt = UTIL_FindEntityByClassname(pEnt, "math_counter")); )
		{
			CMathCounter* pCounter = static_cast<CMathCounter*>(pEnt);
			float flValue = pCounter->GetCounterValue();
			AddEntry(vecEntries, pEnt->GetName(), (int)(flValue + 0.5f), true, pEnt);
		}

		// 2) Health pools stored directly on breakable/physbox entities
		static const char* s_HealthClasses[] = { "func_physbox", "func_physbox_multiplayer", "func_breakable" };
		for (const char* pszClass : s_HealthClasses)
		{
			for (CBaseEntity* pEnt = nullptr; (pEnt = UTIL_FindEntityByClassname(pEnt, pszClass)); )
			{
				int iHealth = pEnt->m_iHealth();
				if (iHealth <= 0 || iHealth > 1000000)
					continue;

				AddEntry(vecEntries, pEnt->GetName(), iHealth, false, pEnt);
			}
		}

		std::sort(vecEntries.begin(), vecEntries.end(),
			[](const NpcHealthEntry_t& a, const NpcHealthEntry_t& b) {
				return ToLowerCopy(a.sDisplayName) < ToLowerCopy(b.sDisplayName);
			});
	}

	void SetRow(CCSCustomHudLayout* pHud, int iRow, const char* pszText, bool bVisible, CCSPlayerController* pController)
	{
		std::string sIndex = std::to_string(iRow);
		pHud->SetDialogVariableString("ItemName-" + sIndex, "Name", pszText, pController);
		pHud->SetDialogVariableString("ItemPlayer-" + sIndex, "Player", "", pController);
		pHud->SetHasClass("Item-" + sIndex, "Hidden", !bVisible, pController);
	}

	void HideAllRows(CCSCustomHudLayout* pHud, CCSPlayerController* pController)
	{
		for (int i = 0; i < NPC_HEALTH_HUD_MAX_ROWS; i++)
			SetRow(pHud, i, "", false, pController);
	}

	void UpdatePlayerHud(CCSCustomHudLayout* pHud, CCSPlayerController* pController, const std::vector<NpcHealthEntry_t>& vecEntries, int iRange)
	{
		int iPosX = g_cvarNpcHealthHudX.Get();
		if (iPosX < 0)
			iPosX = 0;
		else if (iPosX > 99)
			iPosX = 99;
		int iPosY = g_cvarNpcHealthHudY.Get();
		if (iPosY < 0)
			iPosY = 0;
		else if (iPosY > 99)
			iPosY = 99;

		std::string sPosX = "HudPosX" + std::to_string(iPosX);
		std::string sPosY = "HudPosY" + std::to_string(iPosY);

		pHud->SetHasClass("HudTextPanel", "Hidden", false, pController);
		pHud->SetHasClass("HudTextPanel", sPosX, true, pController);
		pHud->SetHasClass("HudTextPanel", sPosY, true, pController);
		pHud->SetHasClass("HudTextPanel", "Scale-100", true, pController);

		CCSPlayerPawn* pPawn = pController->GetPlayerPawn();
		if (!pPawn || !pPawn->IsAlive())
		{
			HideAllRows(pHud, pController);
			return;
		}

		Vector vecPlayerOrigin = pPawn->GetAbsOrigin();
		float flRangeSqr = (float)iRange * (float)iRange;

		int iRow = 0;
		for (const auto& entry : vecEntries)
		{
			if (iRow >= NPC_HEALTH_HUD_MAX_ROWS)
				break;

			if (iRange > 0 && entry.bHasOrigin)
			{
				if (vecPlayerOrigin.DistToSqr(entry.vecOrigin) > flRangeSqr)
					continue;
			}

			std::string sText = entry.sDisplayName + " : " + std::to_string(entry.iValue);
			SetRow(pHud, iRow, sText.c_str(), true, pController);
			iRow++;
		}

		for (int i = iRow; i < NPC_HEALTH_HUD_MAX_ROWS; i++)
			SetRow(pHud, i, "", false, pController);
	}

	float NpcHealth_UpdateHud()
	{
		std::vector<NpcHealthEntry_t> vecEntries;
		if (g_cvarNpcHealthHud.Get())
			CollectEntries(vecEntries);

		if (vecEntries.empty())
		{
			if (CCSCustomHudLayout* pHud = g_hNpcHealthHud.Get())
			{
				for (int i = 0; i < MAX_PLAYERS; i++)
				{
					CCSPlayerController* pController = CCSPlayerController::FromSlot(i);
					if (!pController)
						continue;
					HideAllRows(pHud, pController);
				}
			}
			return NPC_HEALTH_HUD_TICKRATE;
		}

		if (!g_hNpcHealthHud.Get())
			g_hNpcHealthHud = CCSCustomHudLayout::Create(NPC_HEALTH_HUD_LAYOUT);

		CCSCustomHudLayout* pHud = g_hNpcHealthHud.Get();
		if (!pHud)
			return NPC_HEALTH_HUD_TICKRATE;

		int iRange = g_cvarNpcHealthHudRange.Get();
		for (int i = 0; i < MAX_PLAYERS; i++)
		{
			CCSPlayerController* pController = CCSPlayerController::FromSlot(i);
			if (!pController)
				continue;

			UpdatePlayerHud(pHud, pController, vecEntries, iRange);
		}

		return NPC_HEALTH_HUD_TICKRATE;
	}
}

void NpcHealth_OnLevelInit(const char* pszMapName)
{
	CTimer::Create(NPC_HEALTH_HUD_TICKRATE, TIMERFLAG_MAP, []() {
		return NpcHealth_UpdateHud();
	});
}
