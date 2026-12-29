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
 * FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "entitylistener.h"
#include "common.h"
#include "cs2_sdk/entity/cbaseentity.h"
#include "cs2_sdk/entity/customhudlayout.h"
#include "cs2fixes.h"
#include "detours.h"
#include "entities.h"
#include "entity/cgamerules.h"
#include "entityclass.h"
#include "entwatch.h"
#include "khook_helpers.h"

#include <cstdio>

CEntityListener* g_pEntityListener = nullptr;

CConVar<bool> g_cvarGrenadeNoBlock("cs2f_noblock_grenades", FCVAR_NONE, "Whether to use noblock on grenade projectiles", false);

// Dark Souls NPC script override: the map addon mounts over game\csgo\scripts\, so a local
// file with the same name is shadowed. Instead, redirect the engine's cs_script loader to
// differently named local compiled copies (ze_ds_*.vjs in game\csgo\scripts\).
static const char* GetDarkSoulsOverrideScript(const char* pszScript)
{
	if (!pszScript || !pszScript[0])
		return nullptr;

	// already one of our local copies, never redirect twice
	if (V_stristr(pszScript, "ze_ds_"))
		return nullptr;

	if (V_stristr(pszScript, "capra_npc"))
		return "scripts/ze_ds_capra_npc.vjs";
	if (V_stristr(pszScript, "crucible_knight_npc"))
		return "scripts/ze_ds_knight_npc.vjs";
	if (V_stristr(pszScript, "skeleton_npc"))
		return "scripts/ze_ds_skeleton_npc.vjs";
	if (V_stristr(pszScript, "snake_npc"))
		return "scripts/ze_ds_snake_npc.vjs";

	return nullptr;
}

// Signature in gamedata/cs2fixes.jsonc: "CS_Script_LoadScript" (server.dll)
// Function args: (scriptSystem, pszScriptPath, unk1, unk2); only the path is changed.
KHook::Return<uint64_t> Detour_CS_Script_LoadScript(void* pScriptSystem, const char* pszScriptPath, void* pUnk1, void* pUnk2);
KHOOK_FUNCTION(CS_Script_LoadScript, Detour_CS_Script_LoadScript, nullptr);

KHook::Return<uint64_t> Detour_CS_Script_LoadScript(void* pScriptSystem, const char* pszScriptPath, void* pUnk1, void* pUnk2)
{
	if (pszScriptPath && (V_stristr(pszScriptPath, "npc") || V_stristr(pszScriptPath, "ze_ds_")))
		Message("[DSOVR] LoadScript '%s'\n", pszScriptPath);

	if (const char* pszNew = GetDarkSoulsOverrideScript(pszScriptPath))
	{
		Message("[DSOVR] redirect script '%s' -> '%s'\n", pszScriptPath, pszNew);

		// Diagnostics: confirm the compiled local script is visible on disk at load time.
		char szDisk[MAX_PATH];
		V_snprintf(szDisk, sizeof(szDisk), "%s/csgo/%s_c", Plat_GetGameDirectory(), pszNew);
		FILE* pFile = fopen(szDisk, "rb");
		Message("[DSOVR] disk check '%s' = %s\n", szDisk, pFile ? "FOUND" : "MISSING");
		if (pFile)
			fclose(pFile);

		uint64_t ret = hookCS_Script_LoadScript->CallOriginal(pScriptSystem, pszNew, pUnk1, pUnk2);
		Message("[DSOVR] CallOriginal('%s') ret=0x%llx\n", pszNew, (unsigned long long)ret);
		if (!ret)
		{
			// New script did not load: fall back to the original path so the map still works.
			Message("[DSOVR] new script returned 0, falling back to original '%s'\n", pszScriptPath);
			uint64_t retOrig = hookCS_Script_LoadScript->CallOriginal(pScriptSystem, pszScriptPath, pUnk1, pUnk2);
			Message("[DSOVR] fallback original ret=0x%llx\n", (unsigned long long)retOrig);
			return {KHook::Action::Supersede, retOrig};
		}
		return {KHook::Action::Supersede, ret};
	}

	return {KHook::Action::Ignore};
}

void CEntityListener::OnEntitySpawned(CEntityInstance* pEntity)
{
#ifdef _DEBUG
	const char* pszClassName = pEntity->m_pEntity->m_designerName.String();
	Message("Entity spawned: %s %s\n", pszClassName, ((CBaseEntity*)pEntity)->m_sUniqueHammerID().Get());
#endif

	if (g_cvarGrenadeNoBlock.Get() && V_stristr(pEntity->GetClassname(), "_projectile"))
		reinterpret_cast<CBaseEntity*>(pEntity)->SetCollisionGroup(COLLISION_GROUP_DEBRIS);

	EntityHandler_OnEntitySpawned(reinterpret_cast<CBaseEntity*>(pEntity));

	if (g_cvarEnableEntWatch.Get())
		EW_OnEntitySpawned(pEntity);
}

void CEntityListener::OnEntityCreated(CEntityInstance* pEntity)
{
	ExecuteOnce(addresses::UTIL_Remove = pEntity->m_pEntity->m_pClass->m_NameToThinkFunc("CBaseEntitySUB_Remove"));

	if (!V_strcmp("cs_gamerules", pEntity->GetClassname()))
		g_pGameRules = reinterpret_cast<CCSGameRulesProxy*>(pEntity)->m_pGameRules;
}

void CEntityListener::OnEntityDeleted(CEntityInstance* pEntity)
{
	EW_OnEntityDeleted(pEntity);

	if (!V_strcmp("custom_hud_layout", pEntity->GetClassname()))
		reinterpret_cast<CCSCustomHudLayout*>(pEntity)->OnEntityDeleted();
}

void CEntityListener::OnEntityParentChanged(CEntityInstance* pEntity, CEntityInstance* pNewParent)
{
}
