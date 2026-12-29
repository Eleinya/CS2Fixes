/**
 * =============================================================================
 * CS2Fixes
 * Copyright (C) 2023-2026 Source2ZE
 * =============================================================================
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License, version 3.0, as published by the
 * Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

// Generic NPC/Boss health HUD (v5).
//
// Automatic whole-map detection (no per-map code):
//   1) math_counter entities whose name looks like a health pool
//   2) func_physbox / func_physbox_multiplayer / func_breakable whose name looks
//      like a hitbox and whose m_iHealth is in a sane range
//
// Change-driven visibility ("only show what is being fought right now"):
//   - Every entry starts hidden. It becomes visible only when its scanned value
//     CHANGES (took damage / was healed / boss fight added HP, etc.), and stays
//     visible for npc_health_hud_linger seconds after the last change.
//   - No entity anchoring is needed: the scan is whole-map and visibility does
//     not depend on positions. npc_health_hud_range defaults to 0 (all map).
//   - The entry whose value just changed is highlighted for 2s.
//
// Optional per-map config (translation / boss flag):
//   addons/cs2fixes/configs/npchealth/maps/<mapname>.jsonc
//   {
//       "slime_hitbox": "淤泥怪",
//       "Asylum_Demon_Health_Counter": { "name": "恶魔", "boss": true }
//   }
//
// Rendering uses the dedicated layout cs2fixes/npchealth_hud:
//   - Boss (config "boss": true, most recently changed) -> top-center panel
//   - Other visible entries -> left-side rounded cards (up to 10)
//   - Health colour: white > 50%, pinkish 30%..50%, red <= 30%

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

#undef snprintf
#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tier0/memdbgon.h"

CConVar<bool> g_cvarNpcHealthHud("npc_health_hud", FCVAR_NONE, "Whether to show the auto-detected NPC/Boss health HUD", true);
CConVar<int> g_cvarNpcHealthHudX("npc_health_hud_x", FCVAR_NONE, "NPC list HUD X position in percent (0-99)", 15, true, 0, true, 99);
CConVar<int> g_cvarNpcHealthHudY("npc_health_hud_y", FCVAR_NONE, "NPC list HUD Y position in percent (0-99)", 5, true, 0, true, 99);
CConVar<int> g_cvarNpcHealthHudBossY("npc_health_hud_boss_y", FCVAR_NONE, "Boss HUD top position in percent (0-99)", 8, true, 0, true, 99);
CConVar<int> g_cvarNpcHealthHudRange("npc_health_hud_range", FCVAR_NONE, "Only show entities within this distance of the player (units); 0 shows all", 0, true, 0, true, 100000);
CConVar<int> g_cvarNpcHealthHudLinger("npc_health_hud_linger", FCVAR_NONE, "Seconds a health entry stays visible after its last value change", 30, true, 1, true, 120);

namespace
{
	constexpr int NPC_HEALTH_HUD_MAX_ROWS = 10;
	constexpr float NPC_HEALTH_HUD_TICKRATE = 0.25f;
	constexpr int NPC_HEALTH_HUD_HOT_TICKS = 8; // 8 * 0.25s = 2s highlight
	constexpr const char* NPC_HEALTH_HUD_LAYOUT = "cs2fixes/npchealth_hud";
	constexpr const char* NPC_HEALTH_CONFIG_DIR = "addons/cs2fixes/configs/npchealth/maps/";

	CHandle<CCSCustomHudLayout> g_hNpcHealthHud;

	struct NpcConfigEntry_t
	{
		std::string sName;
		bool bBoss = false;
	};

	struct NpcTrack_t
	{
		int iLastValue = 0;
		int iMax = 0;
		int iHotTicks = 0;
		int iLingerTicks = 0;      // > 0 => entry is currently shown
		int iLastChangeTick = -1;  // scan counter of the last value change
	};

	struct NpcHealthEntry_t
	{
		std::string sKey;         // unique per entity: cleaned lowercase name + "#" + entity index
		std::string sRawName;
		std::string sBaseKey;
		std::string sDisplayName;
		int iValue = 0;
		int iMax = 0;
		int iPct = 0;
		int iLastChangeTick = -1;
		Vector vecOrigin = Vector(0, 0, 0);
		bool bHasOrigin = false;
		bool bIsCounter = false;
		bool bBoss = false;
		bool bHot = false;
	};

	struct RowCache_t
	{
		bool bVisible = false;
		std::string sKey;
		std::string sName;
		int iCur = -1;
		int iMax = -1;
		int iPct = -1;
		int iState = 0;
		bool bActive = false;
	};

	struct BossCache_t
	{
		bool bVisible = false;
		std::string sKey;
		std::string sName;
		int iCur = -1;
		int iMax = -1;
		int iPct = -1;
		int iState = 0;
		bool bActive = false;
	};

	std::unordered_map<std::string, NpcConfigEntry_t> g_mapNpcConfig;
	std::unordered_map<std::string, NpcTrack_t> g_mapTracks;

	RowCache_t g_RowCache[MAX_PLAYERS][NPC_HEALTH_HUD_MAX_ROWS];
	BossCache_t g_BossCache[MAX_PLAYERS];
	bool g_bSlotInit[MAX_PLAYERS] = {};
	int g_iLastPosX[MAX_PLAYERS] = {};
	int g_iLastPosY[MAX_PLAYERS] = {};
	int g_iLastBossY[MAX_PLAYERS] = {};

	// False while the game is on its idle/menu map: the custom HUD layout is not ready there
	// (spawning one or writing its per-slot state during the menu boot crashes the server).
	bool g_bRealMap = false;
	int g_iScanTick = 0;

	bool IsRealMapName(const char* pszMapName)
	{
		if (!pszMapName || !pszMapName[0])
			return false;
		if (pszMapName[0] == '<')
			return false;

		std::string sLower = pszMapName;
		for (char& c : sLower)
			c = (char)tolower((unsigned char)c);

		return sLower != "idle" && sLower != "empty";
	}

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

	std::string StripRuntimeDecorations(const std::string& sRaw)
	{
		std::string s = sRaw;

		if (s.rfind("[PR#]", 0) == 0)
			s.erase(0, 5);

		// Runtime-instanced entities get a "_<entity index>" suffix, e.g.
		// "[PR#]capra_01_hitbox&0000" becomes "capra_01_hitbox_121". Entity indices never
		// have a leading zero, unlike authored names such as "capra_01", so only strip a
		// trailing "_<digits>" when its first digit is not '0'.
		size_t nUnderscore = s.rfind('_');
		if (nUnderscore != std::string::npos && nUnderscore + 1 < s.size())
		{
			bool bAllDigits = true;
			for (size_t i = nUnderscore + 1; i < s.size(); i++)
			{
				if (!isdigit((unsigned char)s[i]))
				{
					bAllDigits = false;
					break;
				}
			}
			if (bAllDigits && s[nUnderscore + 1] != '0')
				s.erase(nUnderscore);
		}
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

		return s;
	}

	static const char* s_NameSuffixes[] = {
		"_hitbox_init", "_hitbox", "_health_counter", "_hp_counter", "_health", "_hp", "_counter", "_hitpoints", "_hitpoint", "_healthbar", "_bar"
	};

	void StripNameSuffixes(std::string& s)
	{
		bool bStripped = true;
		while (bStripped)
		{
			bStripped = false;
			std::string sLower = ToLowerCopy(s);
			for (const char* pszSuffix : s_NameSuffixes)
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
	}

	// "Borov_01_hitbox&0000" -> "Borov 01", "Broodmother_Health_Counter" -> "Broodmother"
	std::string CleanupEntityName(const std::string& sRaw)
	{
		std::string s = StripRuntimeDecorations(sRaw);
		StripNameSuffixes(s);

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

	// Lowercase base key used to pair a counter with its hitbox(es):
	// "Asylum_Demon_Health_Counter" and "[PR#]Asylum_Demon_Hitbox&0000" -> "asylum_demon"
	std::string GetBaseNameKey(const std::string& sRaw)
	{
		std::string s = ToLowerCopy(StripRuntimeDecorations(sRaw));
		StripNameSuffixes(s);
		return s;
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

	void ResetSlotCache(int iSlot)
	{
		if (iSlot < 0 || iSlot >= MAX_PLAYERS)
			return;
		for (int r = 0; r < NPC_HEALTH_HUD_MAX_ROWS; r++)
			g_RowCache[iSlot][r] = RowCache_t();
		g_BossCache[iSlot] = BossCache_t();
		g_iLastPosX[iSlot] = -1;
		g_iLastPosY[iSlot] = -1;
		g_iLastBossY[iSlot] = -1;
		g_bSlotInit[iSlot] = false;
	}

	void ResetAllCaches()
	{
		for (int i = 0; i < MAX_PLAYERS; i++)
			ResetSlotCache(i);
	}

	void LoadNpcHealthConfig(const char* pszMapName)
	{
		g_mapNpcConfig.clear();

		if (!pszMapName || !pszMapName[0])
			return;

		char szPath[MAX_PATH];
		V_snprintf(szPath, sizeof(szPath), "%s/csgo/%s%s.jsonc", Plat_GetGameDirectory(), NPC_HEALTH_CONFIG_DIR, pszMapName);

		std::ifstream jsoncFile(szPath);
		if (!jsoncFile.is_open())
			return;

		nlohmann::json jsonRoot = nlohmann::json::parse(jsoncFile, nullptr, false, true);
		if (jsonRoot.is_discarded() || !jsonRoot.is_object())
		{
			Message("[NPCHealth] Failed to parse config %s\n", szPath);
			return;
		}

		for (auto& [sCfgKey, jsonVal] : jsonRoot.items())
		{
			NpcConfigEntry_t cfg;

			if (jsonVal.is_string())
			{
				cfg.sName = jsonVal.get<std::string>();
			}
			else if (jsonVal.is_object())
			{
				if (jsonVal.contains("name") && jsonVal["name"].is_string())
					cfg.sName = jsonVal["name"].get<std::string>();
				if (jsonVal.contains("boss") && jsonVal["boss"].is_boolean())
					cfg.bBoss = jsonVal["boss"].get<bool>();
			}
			else
			{
				continue;
			}

			std::string sNormKey = ToLowerCopy(StripRuntimeDecorations(sCfgKey));
			if (!sNormKey.empty())
				g_mapNpcConfig[sNormKey] = cfg;
		}
	}

	const NpcConfigEntry_t* FindConfig(const std::string& sFullKey, const std::string& sBaseKey)
	{
		auto it = g_mapNpcConfig.find(sFullKey);
		if (it != g_mapNpcConfig.end())
			return &it->second;

		if (!sBaseKey.empty())
		{
			it = g_mapNpcConfig.find(sBaseKey);
			if (it != g_mapNpcConfig.end())
				return &it->second;
		}

		return nullptr;
	}

	void BuildEntries(std::vector<NpcHealthEntry_t>& vecEntries)
	{
		static const char* s_BadPatterns[] = { "extra", "addhealth", "tottal", "total", "damage", "maxhealth", "minhealth", "shield", "block", "fmb", "init", "sethealth" };

		std::unordered_map<std::string, NpcTrack_t> mapNewTracks;
		g_iScanTick++;

		int iLingerSeconds = g_cvarNpcHealthHudLinger.Get();
		if (iLingerSeconds < 1)
			iLingerSeconds = 1;
		int iLingerTicks = (int)(iLingerSeconds / NPC_HEALTH_HUD_TICKRATE + 0.5f);
		if (iLingerTicks < 1)
			iLingerTicks = 1;

		auto IsBadName = [](const std::string& sLower) {
			for (const char* pszPattern : s_BadPatterns)
			{
				if (sLower.find(pszPattern) != std::string::npos)
					return true;
			}
			return false;
		};

		auto AddEntry = [&](const char* pszRawName, int iValue, bool bCounter, bool bHasOrigin, const Vector& vecOrigin, int iEntIndex) {
			if (!pszRawName || !pszRawName[0])
				return;

			std::string sRaw = pszRawName;
			std::string sCleanKey = ToLowerCopy(StripRuntimeDecorations(sRaw));
			if (sCleanKey.empty())
				return;

			// Entities may share the same targetname (e.g. two slime_hitbox); key tracks per entity instance.
			std::string sKey = sCleanKey + "#" + std::to_string(iEntIndex);
			if (mapNewTracks.find(sKey) != mapNewTracks.end())
				return;

			NpcTrack_t track;
			auto itOld = g_mapTracks.find(sKey);
			if (itOld != g_mapTracks.end())
			{
				track = itOld->second;
				if (iValue != track.iLastValue)
				{
					// Value changed (damaged / healed / boss fight extra HP): show it and
					// restart the linger countdown.
					track.iLingerTicks = iLingerTicks;
					track.iHotTicks = NPC_HEALTH_HUD_HOT_TICKS;
					track.iLastChangeTick = g_iScanTick;
				}
				else
				{
					track.iLingerTicks = std::max(0, track.iLingerTicks - 1);
					track.iHotTicks = std::max(0, track.iHotTicks - 1);
				}
				if (iValue > track.iMax)
					track.iMax = iValue;
			}
			else
			{
				// First time this entity is seen on the map: remember the value but keep it
				// hidden until it actually changes.
				track.iMax = iValue;
				track.iHotTicks = 0;
				track.iLingerTicks = 0;
				track.iLastChangeTick = -1;
			}
			track.iLastValue = iValue;
			mapNewTracks[sKey] = track;

			// Still hidden: nothing to draw for this entity right now.
			if (track.iLingerTicks <= 0)
				return;

			NpcHealthEntry_t entry;
			entry.sKey = sKey;
			entry.sRawName = sRaw;
			entry.sBaseKey = GetBaseNameKey(sRaw);
			entry.iValue = iValue;
			entry.iMax = std::max(track.iMax, iValue);
			entry.iPct = entry.iMax > 0 ? (int)((int64_t)entry.iValue * 100 / entry.iMax) : 0;
			if (entry.iPct < 0)
				entry.iPct = 0;
			else if (entry.iPct > 100)
				entry.iPct = 100;
			entry.iLastChangeTick = track.iLastChangeTick;
			entry.vecOrigin = vecOrigin;
			entry.bHasOrigin = bHasOrigin;
			entry.bIsCounter = bCounter;
			entry.bHot = track.iHotTicks > 0;

			const NpcConfigEntry_t* pCfg = FindConfig(sCleanKey, entry.sBaseKey);
			if (pCfg && !pCfg->sName.empty())
				entry.sDisplayName = pCfg->sName;
			else
				entry.sDisplayName = CleanupEntityName(sRaw);
			if (pCfg)
				entry.bBoss = pCfg->bBoss;

			vecEntries.push_back(entry);
		};

		// 1) Health pools stored in math_counters (most entity-based bosses)
		for (CBaseEntity* pEnt = nullptr; (pEnt = UTIL_FindEntityByClassname(pEnt, "math_counter")); )
		{
			const char* pszName = pEnt->GetName();
			if (!pszName || !pszName[0])
				continue;

			std::string sLower = ToLowerCopy(pszName);
			if (IsBadName(sLower))
				continue;
			// Also accept names ending in "hp" (e.g. ze_dark_souls' IronGolemHp counter).
			const bool bEndsWithHp = sLower.size() >= 2 && sLower.compare(sLower.size() - 2, 2, "hp") == 0;
			if (!ContainsAny(sLower, { "health", "hitpoint", "_hp", "hp_" }) && !bEndsWithHp)
				continue;

			CMathCounter* pCounter = static_cast<CMathCounter*>(pEnt);
			float flValue = pCounter->GetCounterValue();
			int iValue = (int)(flValue + 0.5f);
			if (iValue <= 0)
				continue;

			Vector vecOrigin;
			bool bHasOrigin = TryGetEntityOrigin(pEnt, vecOrigin);
			AddEntry(pszName, iValue, true, bHasOrigin, vecOrigin, pEnt->GetEntityIndex().Get());
		}

		// 2) Health pools stored directly on breakable/physbox entities.
		static const char* s_HealthClasses[] = { "func_physbox", "func_physbox_multiplayer", "func_breakable" };
		for (const char* pszClass : s_HealthClasses)
		{
			for (CBaseEntity* pEnt = nullptr; (pEnt = UTIL_FindEntityByClassname(pEnt, pszClass)); )
			{
				const char* pszName = pEnt->GetName();
				if (!pszName || !pszName[0])
					continue;

				std::string sLower = ToLowerCopy(pszName);
				if (IsBadName(sLower))
					continue;
				if (!ContainsAny(sLower, { "hitbox", "health", "hitpoint", "_hp", "boss", "npc", "monster" }))
					continue;

				int iHealth = pEnt->m_iHealth();
				if (iHealth <= 0 || iHealth > 1000000)
					continue;

				Vector vecOrigin;
				bool bHasOrigin = TryGetEntityOrigin(pEnt, vecOrigin);
				AddEntry(pszName, iHealth, false, bHasOrigin, vecOrigin, pEnt->GetEntityIndex().Get());
			}
		}

		std::sort(vecEntries.begin(), vecEntries.end(),
			[](const NpcHealthEntry_t& a, const NpcHealthEntry_t& b) {
				std::string sA = ToLowerCopy(a.sDisplayName);
				std::string sB = ToLowerCopy(b.sDisplayName);
				if (sA != sB)
					return sA < sB;
				return a.sKey < b.sKey;
			});

		g_mapTracks = std::move(mapNewTracks);
	}

	int GetStateFromPct(int iPct)
	{
		if (iPct <= 30)
			return 2; // low / red
		if (iPct <= 50)
			return 1; // mid / pinkish
		return 0;     // normal / white
	}

	const char* GetStateClassName(int iState)
	{
		if (iState == 2)
			return "State-Low";
		if (iState == 1)
			return "State-Mid";
		return "";
	}

	void UpdateRow(CCSCustomHudLayout* pHud, CCSPlayerController* pController, int iSlot, int iRow, const NpcHealthEntry_t* pEntry)
	{
		const std::string sIdx = std::to_string(iRow);
		const std::string sPanel = "Card-" + sIdx;
		const std::string sFill = "CardFill-" + sIdx;
		RowCache_t& cache = g_RowCache[iSlot][iRow];

		if (!pEntry)
		{
			if (cache.bVisible)
			{
				pHud->SetHasClass(sPanel, "Hidden", true, pController);
				cache.bVisible = false;
				cache.sKey.clear();
			}
			return;
		}

		int iState = GetStateFromPct(pEntry->iPct);
		bool bActive = pEntry->bHot;
		bool bNewCard = !cache.bVisible || cache.sKey != pEntry->sKey;

		if (bNewCard)
		{
			pHud->SetDialogVariableString("CardName-" + sIdx, "Name", pEntry->sDisplayName, pController);
			pHud->SetDialogVariableString("CardCur-" + sIdx, "Cur", std::to_string(pEntry->iValue), pController);
			pHud->SetDialogVariableString("CardMax-" + sIdx, "Max", "/ " + std::to_string(pEntry->iMax), pController);
			cache.sName = pEntry->sDisplayName;
			cache.iCur = pEntry->iValue;
			cache.iMax = pEntry->iMax;
			cache.sKey = pEntry->sKey;
		}
		else
		{
			if (cache.sName != pEntry->sDisplayName)
			{
				pHud->SetDialogVariableString("CardName-" + sIdx, "Name", pEntry->sDisplayName, pController);
				cache.sName = pEntry->sDisplayName;
			}
			if (cache.iCur != pEntry->iValue)
			{
				pHud->SetDialogVariableString("CardCur-" + sIdx, "Cur", std::to_string(pEntry->iValue), pController);
				cache.iCur = pEntry->iValue;
			}
			if (cache.iMax != pEntry->iMax)
			{
				pHud->SetDialogVariableString("CardMax-" + sIdx, "Max", "/ " + std::to_string(pEntry->iMax), pController);
				cache.iMax = pEntry->iMax;
			}
		}

		if (cache.iPct != pEntry->iPct)
		{
			if (cache.iPct >= 0)
				pHud->SetHasClass(sFill, "W-" + std::to_string(cache.iPct), false, pController);
			pHud->SetHasClass(sFill, "W-" + std::to_string(pEntry->iPct), true, pController);
			cache.iPct = pEntry->iPct;
		}

		if (cache.iState != iState)
		{
			if (cache.iState > 0)
				pHud->SetHasClass(sPanel, GetStateClassName(cache.iState), false, pController);
			if (iState > 0)
				pHud->SetHasClass(sPanel, GetStateClassName(iState), true, pController);
			cache.iState = iState;
		}

		if (cache.bActive != bActive)
		{
			pHud->SetHasClass(sPanel, "Active", bActive, pController);
			cache.bActive = bActive;
		}

		if (!cache.bVisible)
		{
			pHud->SetHasClass(sPanel, "Hidden", false, pController);
			cache.bVisible = true;
		}
	}

	void UpdateBoss(CCSCustomHudLayout* pHud, CCSPlayerController* pController, int iSlot, const NpcHealthEntry_t* pEntry)
	{
		BossCache_t& cache = g_BossCache[iSlot];

		if (!pEntry)
		{
			if (cache.bVisible)
			{
				pHud->SetHasClass("BossCard", "Hidden", true, pController);
				cache.bVisible = false;
				cache.sKey.clear();
			}
			return;
		}

		int iState = GetStateFromPct(pEntry->iPct);
		bool bActive = pEntry->bHot;
		bool bNewCard = !cache.bVisible || cache.sKey != pEntry->sKey;

		if (bNewCard)
		{
			pHud->SetDialogVariableString("BossName", "Name", pEntry->sDisplayName, pController);
			pHud->SetDialogVariableString("BossCur", "Cur", std::to_string(pEntry->iValue), pController);
			pHud->SetDialogVariableString("BossMax", "Max", "/ " + std::to_string(pEntry->iMax), pController);
			cache.sName = pEntry->sDisplayName;
			cache.iCur = pEntry->iValue;
			cache.iMax = pEntry->iMax;
			cache.sKey = pEntry->sKey;
		}
		else
		{
			if (cache.sName != pEntry->sDisplayName)
			{
				pHud->SetDialogVariableString("BossName", "Name", pEntry->sDisplayName, pController);
				cache.sName = pEntry->sDisplayName;
			}
			if (cache.iCur != pEntry->iValue)
			{
				pHud->SetDialogVariableString("BossCur", "Cur", std::to_string(pEntry->iValue), pController);
				cache.iCur = pEntry->iValue;
			}
			if (cache.iMax != pEntry->iMax)
			{
				pHud->SetDialogVariableString("BossMax", "Max", "/ " + std::to_string(pEntry->iMax), pController);
				cache.iMax = pEntry->iMax;
			}
		}

		if (cache.iPct != pEntry->iPct)
		{
			if (cache.iPct >= 0)
				pHud->SetHasClass("BossFill", "W-" + std::to_string(cache.iPct), false, pController);
			pHud->SetHasClass("BossFill", "W-" + std::to_string(pEntry->iPct), true, pController);
			cache.iPct = pEntry->iPct;
		}

		if (cache.iState != iState)
		{
			if (cache.iState > 0)
				pHud->SetHasClass("BossCard", GetStateClassName(cache.iState), false, pController);
			if (iState > 0)
				pHud->SetHasClass("BossCard", GetStateClassName(iState), true, pController);
			cache.iState = iState;
		}

		if (cache.bActive != bActive)
		{
			pHud->SetHasClass("BossCard", "Active", bActive, pController);
			cache.bActive = bActive;
		}

		if (!cache.bVisible)
		{
			pHud->SetHasClass("BossCard", "Hidden", false, pController);
			cache.bVisible = true;
		}
	}

	void HidePlayerHud(CCSCustomHudLayout* pHud, CCSPlayerController* pController, int iSlot)
	{
		for (int r = 0; r < NPC_HEALTH_HUD_MAX_ROWS; r++)
			UpdateRow(pHud, pController, iSlot, r, nullptr);
		UpdateBoss(pHud, pController, iSlot, nullptr);
	}

	void ApplyPositionClasses(CCSCustomHudLayout* pHud, CCSPlayerController* pController, int iSlot, int iPosX, int iPosY, int iBossY)
	{
		if (g_iLastPosX[iSlot] != iPosX)
		{
			if (g_iLastPosX[iSlot] >= 0)
				pHud->SetHasClass("ListPanel", "ListPosX-" + std::to_string(g_iLastPosX[iSlot]), false, pController);
			pHud->SetHasClass("ListPanel", "ListPosX-" + std::to_string(iPosX), true, pController);
			g_iLastPosX[iSlot] = iPosX;
		}

		if (g_iLastPosY[iSlot] != iPosY)
		{
			if (g_iLastPosY[iSlot] >= 0)
				pHud->SetHasClass("ListPanel", "ListPosY-" + std::to_string(g_iLastPosY[iSlot]), false, pController);
			pHud->SetHasClass("ListPanel", "ListPosY-" + std::to_string(iPosY), true, pController);
			g_iLastPosY[iSlot] = iPosY;
		}

		if (g_iLastBossY[iSlot] != iBossY)
		{
			if (g_iLastBossY[iSlot] >= 0)
				pHud->SetHasClass("BossCard", "BossPosY-" + std::to_string(g_iLastBossY[iSlot]), false, pController);
			pHud->SetHasClass("BossCard", "BossPosY-" + std::to_string(iBossY), true, pController);
			g_iLastBossY[iSlot] = iBossY;
		}
	}

	int ClampPercent(int iValue)
	{
		if (iValue < 0)
			return 0;
		if (iValue > 99)
			return 99;
		return iValue;
	}

	void UpdatePlayerHud(CCSCustomHudLayout* pHud, CCSPlayerController* pController, int iSlot, const std::vector<NpcHealthEntry_t>& vecEntries, int iRange)
	{
		int iPosX = ClampPercent(g_cvarNpcHealthHudX.Get());
		int iPosY = ClampPercent(g_cvarNpcHealthHudY.Get());
		int iBossY = ClampPercent(g_cvarNpcHealthHudBossY.Get());

		ApplyPositionClasses(pHud, pController, iSlot, iPosX, iPosY, iBossY);

		CCSPlayerPawn* pPawn = pController->GetPlayerPawn();
		if (!pPawn || !pPawn->IsAlive())
		{
			HidePlayerHud(pHud, pController, iSlot);
			return;
		}

		Vector vecPlayerOrigin = pPawn->GetAbsOrigin();
		float flRangeSqr = (float)iRange * (float)iRange;

		// Pick the Boss entry whose value changed most recently (the one being fought now).
		const NpcHealthEntry_t* pBoss = nullptr;
		for (const auto& entry : vecEntries)
		{
			if (!entry.bBoss)
				continue;

			if (iRange > 0 && entry.bHasOrigin)
			{
				if (vecPlayerOrigin.DistToSqr(entry.vecOrigin) > flRangeSqr)
					continue;
			}

			if (!pBoss || entry.iLastChangeTick > pBoss->iLastChangeTick)
				pBoss = &entry;
		}

		UpdateBoss(pHud, pController, iSlot, pBoss);

		int iRow = 0;
		for (const auto& entry : vecEntries)
		{
			if (iRow >= NPC_HEALTH_HUD_MAX_ROWS)
				break;
			if (pBoss && &entry == pBoss)
				continue;

			if (iRange > 0 && entry.bHasOrigin)
			{
				if (vecPlayerOrigin.DistToSqr(entry.vecOrigin) > flRangeSqr)
					continue;
			}

			UpdateRow(pHud, pController, iSlot, iRow, &entry);
			iRow++;
		}

		for (int r = iRow; r < NPC_HEALTH_HUD_MAX_ROWS; r++)
			UpdateRow(pHud, pController, iSlot, r, nullptr);
	}

	float NpcHealth_UpdateHud()
	{
		// Never touch the HUD while the game is still on its idle / main-menu map.
		if (!g_bRealMap)
			return NPC_HEALTH_HUD_TICKRATE;

		std::vector<NpcHealthEntry_t> vecEntries;
		if (g_cvarNpcHealthHud.Get())
			BuildEntries(vecEntries);

		int iRange = g_cvarNpcHealthHudRange.Get();
		for (int i = 0; i < MAX_PLAYERS; i++)
		{
			CCSPlayerController* pController = CCSPlayerController::FromSlot(i);
			if (!pController)
			{
				if (g_bSlotInit[i])
					ResetSlotCache(i);
				continue;
			}

			CCSCustomHudLayout* pHud = g_hNpcHealthHud.Get();

			// Only drive a slot's layout state after that player has actually spawned alive
			// once on a real map; before that the per-slot layout state may not exist yet.
			CCSPlayerPawn* pPawn = pController->GetPlayerPawn();
			bool bAlive = pPawn && pPawn->IsAlive();
			if (!bAlive || !g_cvarNpcHealthHud.Get())
			{
				if (g_bSlotInit[i] && pHud)
					HidePlayerHud(pHud, pController, i);
				continue;
			}

			// Lazy creation, same as v2: only spawn the layout entity on a real map while
			// a live player exists and there is at least one health entry to draw.
			if (!pHud)
			{
				if (vecEntries.empty())
					continue;
				g_hNpcHealthHud = CCSCustomHudLayout::Create(NPC_HEALTH_HUD_LAYOUT);
				ResetSlotCache(i);
				pHud = g_hNpcHealthHud.Get();
				if (!pHud)
					continue;
			}

			if (!g_bSlotInit[i])
			{
				ResetSlotCache(i);
				g_bSlotInit[i] = true;
			}

			UpdatePlayerHud(pHud, pController, i, vecEntries, iRange);
		}

		return NPC_HEALTH_HUD_TICKRATE;
	}
}

void NpcHealth_OnLevelInit(const char* pszMapName)
{
	g_bRealMap = IsRealMapName(pszMapName);
	g_mapTracks.clear();
	ResetAllCaches();
	if (g_bRealMap)
		LoadNpcHealthConfig(pszMapName);

	CTimer::Create(NPC_HEALTH_HUD_TICKRATE, TIMERFLAG_MAP, []() {
		return NpcHealth_UpdateHud();
	});
}
