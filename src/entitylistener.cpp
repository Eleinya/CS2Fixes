// dsovr trigger 2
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
#include "entities.h"
#include "entity/cgamerules.h"
#include "entityclass.h"
#include "entwatch.h"

CEntityListener* g_pEntityListener = nullptr;

CConVar<bool> g_cvarGrenadeNoBlock("cs2f_noblock_grenades", FCVAR_NONE, "Whether to use noblock on grenade projectiles", false);

// Dark Souls NPC script override: map the map addon's cs_script names to local compiled copies
// placed under game\csgo\scripts\ with different names (a new name is not shadowed by the addon).
static const char* GetDarkSoulsOverrideScript(const char* pszScript)
{
	if (!pszScript || !pszScript[0])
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

void CEntityListener::OnEntitySpawned(CEntityInstance* pEntity)
{
#ifdef _DEBUG
	const char* pszClassName = pEntity->m_pEntity->m_designerName.String();
	Message("Entity spawned: %s %s\n", pszClassName, ((CBaseEntity*)pEntity)->m_sUniqueHammerID().Get());
#endif

	if (!V_strcasecmp(pEntity->GetClassname(), "point_script"))
	{
		CBaseEntity* pScriptEnt = reinterpret_cast<CBaseEntity*>(pEntity);
		const char* pszScript = pScriptEnt->m_iszPrivateVScripts.IsValid() ? pScriptEnt->m_iszPrivateVScripts.String() : "";
		const char* pszMap = GetGlobals() ? GetGlobals()->mapname.ToCStr() : "";
		const char* pszEntName = pScriptEnt->GetName();

		if (V_stristr(pszMap, "ze_dark_souls"))
		{
			Message("[DSOVR] point_script '%s' script='%s'\n", pszEntName ? pszEntName : "", pszScript);

			if (const char* pszNew = GetDarkSoulsOverrideScript(pszScript))
			{
				pScriptEnt->m_iszPrivateVScripts = g_pEntitySystem->AllocPooledString(pszNew);
				Message("[DSOVR] redirect '%s' -> '%s'\n", pszScript, pszNew);
			}
		}
	}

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
