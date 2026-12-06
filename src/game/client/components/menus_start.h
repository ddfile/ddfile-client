/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#ifndef GAME_CLIENT_COMPONENTS_MENUS_START_H
#define GAME_CLIENT_COMPONENTS_MENUS_START_H

#include <engine/client/ddfile_update.h>

#include <game/client/component.h>
#include <game/client/ui_rect.h>

class CMenusStart : public CComponentInterfaces
{
public:
	void RenderStartMenu(CUIRect MainView);

private:
#if defined(CONF_FAMILY_WINDOWS)
#if defined(CONF_FAMILY_WINDOWS)
	CDDFileUpdate m_DDFileUpdate;
#endif
#endif
	bool CheckHotKey(int Key) const;
};

#endif
