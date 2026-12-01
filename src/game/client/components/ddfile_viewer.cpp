#include "ddfile_viewer.h"

#include <base/log.h>
#include <base/mem.h>

#include <engine/graphics.h>
#include <engine/shared/config.h>
#include <engine/storage.h>
#include <engine/textrender.h>

#include <game/client/animstate.h>
#include <game/client/gameclient.h>
#include <game/client/ui.h>
#include <game/localization.h>
#include <game/version.h>

#include <algorithm>
#include <cmath>

void CDDFileViewer::OnInit()
{
	CNetObjHandler Handler;
	for(int Type = 0; Type < NUM_NETOBJTYPES; ++Type)
		m_Delta.SetStaticsize(Type, Handler.GetObjSize(Type));
}

const char *CDDFileViewer::Open(const char *pPath)
{
	if(Active() || Client()->State() != IClient::STATE_ONLINE || !GameClient()->Map()->IsLoaded())
		return Localize("Viewer needs an active map.");
	if(!pPath[0])
		return Localize("Set ddfile_viewer_demo to a local .demo in F1 first.");

	auto pPlayer = std::make_unique<CDemoPlayer>(&m_Delta, &m_Delta, false);
	CDemoHeader Header;
	CTimelineMarkers Markers;
	CMapInfo Map;
	const int StorageType = IStorage::TYPE_ALL_OR_ABSOLUTE;
	if(!pPlayer->GetDemoInfo(Storage(), Console(), pPath, StorageType, &Header, &Markers, &Map))
		return Localize("Could not read the local demo.");
	if(str_comp(Header.m_aNetversion, GAME_NETVERSION) != 0)
		return Localize("The Viewer prototype supports 0.6 demos.");
	if(!Map.m_Sha256 || *Map.m_Sha256 != GameClient()->Map()->Sha256() || str_comp(Map.m_aName, GameClient()->Map()->BaseName()) != 0)
		return Localize("The demo must use the current map version.");

	// The demo decoder owns its snapshots. Preserve the regular demo editor's markers.
	const int SliceBegin = g_Config.m_ClDemoSliceBegin;
	const int SliceEnd = g_Config.m_ClDemoSliceEnd;
	const int Result = pPlayer->Load(Storage(), Console(), pPath, StorageType);
	g_Config.m_ClDemoSliceBegin = SliceBegin;
	g_Config.m_ClDemoSliceEnd = SliceEnd;
	if(Result != 0)
		return Localize("Could not open the local demo.");
	if(pPlayer->IsSixup() || pPlayer->GetMapInfo()->m_Sha256 != Map.m_Sha256 || str_comp(pPlayer->GetMapInfo()->m_aName, Map.m_aName) != 0)
	{
		pPlayer->Stop();
		return Localize("The demo changed before it could be opened.");
	}

	m_Current = {};
	m_Previous = {};
	m_pPlayer = std::move(pPlayer);
	m_pPlayer->SetListener(this);
	m_pPlayer->Play();
	if(!m_pPlayer->IsPlaying())
	{
		m_pPlayer.reset();
		return Localize("The demo contains no playable frames.");
	}
	GameClient()->m_Menus.SetActive(false);
	ReleaseGameInput();
	log_info("ddfile/viewer", "opened on server tick %d", Client()->GameTick(0));
	return nullptr;
}

void CDDFileViewer::ReleaseGameInput()
{
	auto &Controls = GameClient()->m_Controls;
	for(int Dummy = 0; Dummy < NUM_DUMMIES; ++Dummy)
	{
		Controls.ResetInput(Dummy);
		Controls.m_aLastData[Dummy].m_Hook = 0;
		Controls.m_aInputData[Dummy].m_Hook = 0;
		Controls.m_aFastInput[Dummy] = Controls.m_aInputData[Dummy];
	}
	Controls.m_FastInputFireAction = false;
	Controls.m_FastInputHookAction = false;
}

void CDDFileViewer::Close()
{
	if(!Active())
		return;
	if(m_pPlayer->IsPlaying())
		m_pPlayer->Stop();
	m_pPlayer.reset();
	ReleaseGameInput();
	log_info("ddfile/viewer", "closed on server tick %d (state %d)", Client()->GameTick(0), Client()->State());
}

void CDDFileViewer::OnUpdate()
{
	if(!Active())
		return;
	if(Client()->State() != IClient::STATE_ONLINE)
	{
		Close();
		return;
	}
	m_pPlayer->Update();
	if(!m_pPlayer->IsPlaying())
		Close();
}

bool CDDFileViewer::OnInput(const IInput::CEvent &Event)
{
	if(!Active())
		return false;
	if(Event.m_Flags & IInput::FLAG_PRESS)
	{
		if(Event.m_Key == KEY_ESCAPE)
			Close();
		else if(Event.m_Key == KEY_SPACE)
		{
			if(m_pPlayer->BaseInfo()->m_Paused)
				m_pPlayer->Unpause();
			else
				m_pPlayer->Pause();
		}
		else if(Event.m_Key == KEY_LEFT || Event.m_Key == KEY_RIGHT)
			m_pPlayer->SeekTime(Event.m_Key == KEY_LEFT ? -5.0f : 5.0f);
	}
	return true;
}

void CDDFileViewer::OnDemoPlayerSnapshot(void *pData, int Size)
{
	const auto *pSnapshot = static_cast<const CSnapshot *>(pData);
	if(!pSnapshot->IsValid(Size))
		return;
	m_Previous = m_Current;
	m_Current = {};
	for(int i = 0; i < pSnapshot->NumItems(); ++i)
	{
		const auto *pItem = pSnapshot->GetItem(i);
		const int Id = pItem->Id();
		if(Id >= MAX_CLIENTS)
			continue;
		if(pItem->InternalType() == NETOBJTYPE_CHARACTER && pSnapshot->GetItemSize(i) == sizeof(CNetObj_Character))
		{
			CNetObj_Character Character;
			mem_copy(&Character, pItem->Data(), sizeof(Character));
			m_Current.m_aCharacters[Id] = Character;
		}
		else if(pItem->InternalType() == NETOBJTYPE_PLAYERINFO && pSnapshot->GetItemSize(i) == sizeof(CNetObj_PlayerInfo))
		{
			CNetObj_PlayerInfo PlayerInfo;
			mem_copy(&PlayerInfo, pItem->Data(), sizeof(PlayerInfo));
			if(PlayerInfo.m_Local)
				m_Current.m_LocalId = Id;
		}
	}
}

void CDDFileViewer::OnDemoPlayerMessage(void *pData, int Size)
{
	// Only replay geometry enters this view. Demo chat and game events stay isolated.
}

vec2 CDDFileViewer::CharacterPosition(int Id) const
{
	const auto &Current = *m_Current.m_aCharacters[Id];
	const vec2 Position(Current.m_X, Current.m_Y);
	const auto &Previous = m_Previous.m_aCharacters[Id];
	if(!Previous)
		return Position;
	const vec2 Old(Previous->m_X, Previous->m_Y);
	if(distance(Old, Position) > 128.0f)
		return Position;
	return mix(Old, Position, std::clamp(m_pPlayer->Info()->m_IntraTick, 0.0f, 1.0f));
}

void CDDFileViewer::OnRender()
{
	if(!Active())
		return;
	const CScreenRect SavedScreen = Graphics()->GetScreen();
	int Focus = m_Current.m_LocalId;
	if(Focus < 0 || !m_Current.m_aCharacters[Focus])
	{
		Focus = -1;
		for(int Id = 0; Id < MAX_CLIENTS && Focus == -1; ++Id)
			if(m_Current.m_aCharacters[Id])
				Focus = Id;
	}
	const vec2 Center = Focus < 0 ? GameClient()->m_Camera.m_Center : CharacterPosition(Focus);
	GameClient()->m_MapLayersBackground.RenderAt(Center, 1.0f);
	Graphics()->MapScreen(Graphics()->MapScreenToWorld(Center.x, Center.y, 100.0f, 100.0f, 100.0f, 0.0f, 0.0f, Graphics()->ScreenAspect(), 1.0f));
	if(const CSkin *pSkin = GameClient()->m_Skins.Find("default"))
	{
		CTeeRenderInfo RenderInfo;
		RenderInfo.Apply(pSkin);
		RenderInfo.m_Size = 64.0f;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			if(const auto &Character = m_Current.m_aCharacters[Id])
			{
				const float Angle = Character->m_Angle / 256.0f;
				RenderTools()->RenderTee(CAnimState::GetIdle(), &RenderInfo, EMOTE_NORMAL, vec2(std::cos(Angle), std::sin(Angle)), CharacterPosition(Id));
			}
		}
	}
	GameClient()->m_MapLayersForeground.RenderAt(Center, 1.0f);
	Ui()->MapScreen();
	const auto *pInfo = m_pPlayer->BaseInfo();
	char aStatus[128];
	str_format(aStatus, sizeof(aStatus), "Viewer   %d / %d s   |   Esc: return   Space: pause   Arrows: seek",
		std::max(0, pInfo->m_CurrentTick - pInfo->m_FirstTick) / SERVER_TICK_SPEED,
		std::max(0, pInfo->m_LastTick - pInfo->m_FirstTick) / SERVER_TICK_SPEED);
	Graphics()->DrawRect(10.0f, 10.0f, 275.0f, 20.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.7f), IGraphics::CORNER_ALL, 4.0f);
	TextRender()->Text(16.0f, 15.0f, 9.0f, aStatus);
	Graphics()->MapScreen(SavedScreen);
}
