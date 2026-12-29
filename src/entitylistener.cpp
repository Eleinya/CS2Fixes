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
#include "ctimer.h"
#include "detours.h"
#include "entities.h"
#include "entity/cgamerules.h"
#include "entityclass.h"
#include "entwatch.h"

CEntityListener* g_pEntityListener = nullptr;

CConVar<bool> g_cvarGrenadeNoBlock("cs2f_noblock_grenades", FCVAR_NONE, "Whether to use noblock on grenade projectiles", false);

// Dark Souls NPC script override.
// The map addon mounts over game\csgo\scripts\, so a local file with the same name is
// shadowed. The modified scripts therefore live under new names (scripts/ze_ds_*.vjs)
// and are loaded by spawning extra point_script entities that reference them. Each new
// script polls for its boss entity and takes it over (same route as the manually typed
// `ent_create point_script { "cs_script" ... }` which was verified in-game).
// Hooking the engine's script loader and swapping the path does NOT work: it returns
// success but the engine never reads the swapped file.
static const char* const kDarkSoulsOverrideScripts[] = {
	"scripts/ze_ds_capra_npc.vjs",
	"scripts/ze_ds_knight_npc.vjs",
	"scripts/ze_ds_skeleton_npc.vjs",
	"scripts/ze_ds_snake_npc.vjs",
};

static void SpawnDarkSoulsOverrideScripts()
{
	for (const char* pszScript : kDarkSoulsOverrideScripts)
	{
		CEntityKeyValues* pKeyValues = g_pEntitySystem->CreateEntityKeyValues();
		pKeyValues->SetString("cs_script", pszScript);
		CBaseEntity* pEntity = g_pEntitySystem->SpawnEntityByClassname<CBaseEntity>("point_script", pKeyValues);
		Message("[DSOVR] spawn point_script cs_script='%s' -> %s\n", pszScript, pEntity ? "OK" : "FAILED");
	}
}

void DS_OnLevelInit(const char* pszMapName)
{
	if (!pszMapName || V_strcmp(pszMapName, "ze_dark_souls"))
		return;

	// OnLevelInit runs before the map is fully spawned; wait a second so the boss entities
	// and the global script VM exist before the scripts start polling.
	CTimer::Create(1.0f, TIMERFLAG_MAP, []() {
		SpawnDarkSoulsOverrideScripts();
		return -1.0f;
	});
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
