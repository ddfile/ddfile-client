#include "ddfile_viewer.h"

#include <base/log.h>
#include <base/process.h>
#include <base/time.h>

#include <engine/external/json-parser/json.h>
#include <engine/graphics.h>
#include <engine/http.h>
#include <engine/shared/config.h>
#include <engine/shared/packer.h>
#include <engine/storage.h>
#include <engine/textrender.h>

#include <game/client/gameclient.h>
#include <game/client/ui.h>
#include <game/gamecore.h>
#include <game/localization.h>
#include <game/version.h>

#include <algorithm>
#include <ctime>
#include <string_view>
#include <utility>

namespace
{
constexpr const char *VIEWER_API = "https://ddfile.tw/api/viewer";
constexpr const char *VIEWER_CACHE = "ddfile-viewer";
constexpr int64_t MAX_DEMO_BYTES = 64 * 1024 * 1024;
constexpr float MAX_POSITION_DISTANCE = 3.0f * 32.0f;
// Stay within the exact float range used by world rendering and collision.
constexpr int MAX_SCENE_COORDINATE = 1 << 23;

std::string BrowserLink(const json_value &Value, std::string_view Prefix)
{
	if(Value.type != json_string)
		return {};
	const std::string_view Path(Value.u.string.ptr, Value.u.string.length);
	if(!Path.starts_with(Prefix) || Path.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/.-~%?=") != std::string_view::npos)
		return {};
	return "https://ddfile.tw" + std::string(Path);
}
}

void CDDFileViewer::OnInit()
{
	for(int Type = 0; Type < NUM_NETOBJTYPES; ++Type)
		m_Delta.SetStaticsize(Type, m_NetObjects.GetObjSize(Type));
	Storage()->ListDirectoryInfo(IStorage::TYPE_SAVE, VIEWER_CACHE, [](const CFsFileInfo *pInfo, int IsDir, int Type, void *pUser) {
		if(!IsDir && pInfo->m_TimeModified > 0 && pInfo->m_TimeModified < std::time(nullptr) - 24 * 60 * 60 &&
			str_startswith(pInfo->m_pName, "preview-") && (str_endswith(pInfo->m_pName, ".demo") || str_endswith(pInfo->m_pName, ".tmp")))
		{
			char aPath[IO_MAX_PATH_LENGTH];
			str_format(aPath, sizeof(aPath), "%s/%s", VIEWER_CACHE, pInfo->m_pName);
			static_cast<IStorage *>(pUser)->RemoveFile(aPath, Type);
		}
		return 0;
	}, Storage());
}

const char *CDDFileViewer::Open(const char *pPath)
{
	if(Active() || Client()->State() != IClient::STATE_ONLINE || !GameClient()->Map()->IsLoaded())
		return Localize("Viewer needs an active map.");
	const auto *pLocal = GameClient()->m_Snap.m_pLocalCharacter;
	m_EntryPosition = pLocal ? std::optional<vec2>(vec2(pLocal->m_X, pLocal->m_Y)) : std::nullopt;
	if(pPath[0])
	{
		const char *pError = PlayLocal(pPath, IStorage::TYPE_ALL_OR_ABSOLUTE);
		if(pError)
			m_EntryPosition.reset();
		return pError;
	}
	FetchArchive();
	return nullptr;
}

const char *CDDFileViewer::PlayLocal(const char *pPath, int StorageType)
{
	auto pPlayer = std::make_unique<CDemoPlayer>(&m_Delta, &m_Delta, false);
	CDemoHeader Header;
	CTimelineMarkers Markers;
	CMapInfo Map;
	if(!pPlayer->GetDemoInfo(Storage(), Console(), pPath, StorageType, &Header, &Markers, &Map))
		return Localize("Could not read the demo.");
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
		return Localize("Could not open the demo.");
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
	// Server demos have no local recording client. Require a known camera ID.
	if(str_comp(Header.m_aType, "server") == 0 && RecordedPlayer() < 0)
		m_EntryPosition.reset();
	m_PositionDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
	m_BestPositionTick = -1;
	m_BestPositionDistance = MAX_POSITION_DISTANCE * MAX_POSITION_DISTANCE;
	GameClient()->m_Menus.SetActive(false);
	ReleaseGameInput();
	log_info("ddfile/viewer", "opened on server tick %d", Client()->GameTick(0));
	return nullptr;
}

void CDDFileViewer::FetchArchive()
{
	char aMap[MAX_MAP_LENGTH * 3 + 1];
	EscapeUrl(aMap, GameClient()->Map()->BaseName());
	char aUrl[512];
	str_format(aUrl, sizeof(aUrl), "%s?map=%s", VIEWER_API, aMap);
	m_pArchiveRequest = HttpGet(aUrl);
	m_pArchiveRequest->Timeout(CTimeout{4000, 12000, 0, 0});
	m_pArchiveRequest->MaxResponseSize(16 * 1024);
	m_pArchiveRequest->FailOnErrorStatus(false);
	Http()->Run(m_pArchiveRequest);
	GameClient()->m_Menus.SetActive(false);
	ReleaseGameInput();
}

int CDDFileViewer::ReadArchiveResponse(const IHttpRequest &Request)
{
	const std::unique_ptr<json_value, decltype(&json_value_free)> pJson(Request.ResultJson(), json_value_free);
	if(!pJson)
		return 0;
	const json_value &Map = (*pJson)["map"];
	const json_value &Runs = (*pJson)["runs"];
	if(Map.type != json_string || std::string_view(Map.u.string.ptr, Map.u.string.length) != GameClient()->Map()->BaseName() || Runs.type != json_array)
		return 0;

	int Count = 0;
	for(unsigned i = 0; i < Runs.u.array.length && Count < (int)m_aArchiveRuns.size(); ++i)
	{
		const json_value &Run = Runs[i];
		const json_value &Id = Run["id"];
		CUuid Uuid;
		if(Id.type != json_string || Id.u.string.length != UUID_MAXSTRSIZE - 1 || ParseUuid(&Uuid, Id) != 0)
			continue;
		auto &Entry = m_aArchiveRuns[Count++];
		FormatUuid(Uuid, Entry.m_aId, sizeof(Entry.m_aId));
		const json_value &Camera = Run["camera"];
		Entry.m_Camera = Camera.type == json_integer && Camera.u.integer >= 0 && Camera.u.integer < MAX_CLIENTS ? (int)Camera.u.integer : -1;
		Entry.m_Archive = BrowserLink(Run["archive"], "/ddfile/ddnet/");
		Entry.m_Comparison = BrowserLink(Run["comparison"], "/ddfile/teehistorian/");
	}
	return Count;
}

void CDDFileViewer::StartDownload()
{
	++m_ArchiveRunIndex;
	Storage()->CreateFolder(VIEWER_CACHE, IStorage::TYPE_SAVE);
	str_format(m_aTemporaryDemo, sizeof(m_aTemporaryDemo), "%s/preview-%d-%lld.demo", VIEWER_CACHE, process_id(), (long long)time_get());
	char aUrl[512];
	str_format(aUrl, sizeof(aUrl), "%s?run=%s", VIEWER_API, m_aArchiveRuns[m_ArchiveRunIndex].m_aId);
	m_pArchiveRequest = HttpGetFile(aUrl, Storage(), m_aTemporaryDemo, IStorage::TYPE_SAVE);
	m_pArchiveRequest->Timeout(CTimeout{4000, 35000, 1024, 8});
	m_pArchiveRequest->MaxResponseSize(MAX_DEMO_BYTES);
	m_pArchiveRequest->FailOnErrorStatus(false);
	m_pArchiveRequest->SkipByFileTime(false);
	m_pArchiveRequest->ValidateBeforeOverwrite(true);
	Http()->Run(m_pArchiveRequest);
}

void CDDFileViewer::RemoveTemporaryDemo()
{
	if(m_aTemporaryDemo[0])
	{
		Storage()->RemoveFile(m_aTemporaryDemo, IStorage::TYPE_SAVE);
		m_aTemporaryDemo[0] = '\0';
	}
}

void CDDFileViewer::UpdateArchive()
{
	if(!m_pArchiveRequest->Done())
		return;
	const auto pRequest = std::exchange(m_pArchiveRequest, nullptr);
	const int Status = pRequest->State() == EHttpState::DONE ? pRequest->StatusCode() : 0;
	const char *pError = Localize("The DDFile archive is temporarily unavailable.");
	if(m_ArchiveRunIndex == -1)
	{
		if(Status == 200)
			m_ArchiveRunCount = ReadArchiveResponse(*pRequest);
		if(m_ArchiveRunCount > 0)
		{
			StartDownload();
			return;
		}
		if(Status == 404)
			pError = Localize("DDFile has no public demo for this map.");
	}
	else
	{
		if(Status == 200)
		{
			pRequest->OnValidation(true);
			if(pRequest->State() == EHttpState::DONE)
			{
				pError = PlayLocal(m_aTemporaryDemo, IStorage::TYPE_SAVE);
				if(!pError)
					return;
			}
		}
		RemoveTemporaryDemo();
		if(Status != 429 && m_ArchiveRunIndex + 1 < m_ArchiveRunCount)
		{
			StartDownload();
			return;
		}
	}
	if(Status == 429)
		pError = Localize("The DDFile archive is busy. Try again shortly.");
	Close();
	GameClient()->m_Menus.PopupWarning(Localize("Viewer"), pError, Localize("Ok"), std::chrono::nanoseconds::zero());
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
	const bool WasActive = Active();
	if(m_pArchiveRequest)
		m_pArchiveRequest->Abort();
	m_pArchiveRequest.reset();
	if(m_pPlayer && m_pPlayer->IsPlaying())
		m_pPlayer->Stop();
	m_pPlayer.reset();
	RemoveTemporaryDemo();
	m_ArchiveRunCount = 0;
	m_ArchiveRunIndex = -1;
	m_EntryPosition.reset();
	m_StartedNearPosition = false;
	if(!WasActive)
		return;
	Ui()->ClosePopupMenus();
	Ui()->SetHotItem(nullptr);
	Ui()->SetActiveItem(nullptr);
	Ui()->ClearHotkeys();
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
	if(m_pArchiveRequest)
	{
		UpdateArchive();
		return;
	}
	if(m_EntryPosition)
	{
		FindStartPosition();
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
	if((Event.m_Flags & IInput::FLAG_PRESS) && Event.m_Key == KEY_ESCAPE)
	{
		Close();
		return true;
	}
	Ui()->OnInput(Event);
	return true;
}

bool CDDFileViewer::OnCursorMove(float x, float y, IInput::ECursorType CursorType)
{
	if(!Active())
		return false;
	Ui()->ConvertMouseMove(&x, &y, CursorType);
	Ui()->OnCursorMove(x, y);
	return true;
}

void CDDFileViewer::OnDemoPlayerSnapshot(void *pData, int Size)
{
	const auto *pSnapshot = static_cast<const CSnapshot *>(pData);
	if(!pSnapshot->IsValid(Size))
		return;
	std::swap(m_Previous, m_Current);
	m_Current.m_aCharacters = {};
	m_Current.m_aAppearance = {};
	m_Current.m_vProjectiles.clear();
	m_Current.m_vPickups.clear();
	m_Current.m_vLasers.clear();
	m_Current.m_LocalId = -1;
	m_Current.m_RoundStartTick.reset();
	CUnpacker Unpacker;
	for(int i = 0; i < pSnapshot->NumItems(); ++i)
	{
		const auto *pItem = pSnapshot->GetItem(i);
		const int Id = pItem->Id();
		// Position matching only needs tees and the recording client's ID.
		if(m_EntryPosition && pItem->InternalType() != NETOBJTYPE_CHARACTER && pItem->InternalType() != NETOBJTYPE_PLAYERINFO)
			continue;
		const int Type = pSnapshot->GetItemType(i);
		if(Type <= 0)
			continue;
		Unpacker.Reset(pItem->Data(), pSnapshot->GetItemSize(i));
		const void *pObject = m_NetObjects.SecureUnpackObj(Type, &Unpacker);
		if(!pObject)
			continue;
		if(Id < MAX_CLIENTS)
		{
			auto &Appearance = m_Current.m_aAppearance[Id];
			switch(Type)
			{
			case NETOBJTYPE_CHARACTER:
			{
				const auto &Character = *static_cast<const CNetObj_Character *>(pObject);
				if(in_range(Character.m_X, -MAX_SCENE_COORDINATE, MAX_SCENE_COORDINATE) &&
					in_range(Character.m_Y, -MAX_SCENE_COORDINATE, MAX_SCENE_COORDINATE))
					m_Current.m_aCharacters[Id] = Character;
				break;
			}
			case NETOBJTYPE_PLAYERINFO:
				if(static_cast<const CNetObj_PlayerInfo *>(pObject)->m_Local)
					m_Current.m_LocalId = Id;
				break;
			case NETOBJTYPE_CLIENTINFO:
			{
				const auto &Info = *static_cast<const CNetObj_ClientInfo *>(pObject);
				IntsToStr(Info.m_aSkin, std::size(Info.m_aSkin), Appearance.m_aSkin, sizeof(Appearance.m_aSkin));
				if(!CSkin::IsValidName(Appearance.m_aSkin))
					str_copy(Appearance.m_aSkin, "default");
				Appearance.m_CustomColors = Info.m_UseCustomColor != 0;
				Appearance.m_BodyColor = Info.m_ColorBody;
				Appearance.m_FeetColor = Info.m_ColorFeet;
				break;
			}
			case NETOBJTYPE_DDNETCHARACTER:
				Appearance.m_Frozen = static_cast<const CNetObj_DDNetCharacter *>(pObject)->m_FreezeEnd != 0;
				break;
			case NETOBJTYPE_DDNETPLAYER:
				Appearance.m_Inactive = (static_cast<const CNetObj_DDNetPlayer *>(pObject)->m_Flags & (EXPLAYERFLAG_AFK | EXPLAYERFLAG_PAUSED)) != 0;
				break;
			}
		}

		switch(Type)
		{
		case NETOBJTYPE_GAMEINFO:
			m_Current.m_RoundStartTick = static_cast<const CNetObj_GameInfo *>(pObject)->m_RoundStartTick;
			break;
		case NETOBJTYPE_PROJECTILE:
		case NETOBJTYPE_DDRACEPROJECTILE:
		case NETOBJTYPE_DDNETPROJECTILE:
			m_Current.m_vProjectiles.emplace_back(Id, ExtractProjectileInfo(Type, pObject, nullptr, nullptr));
			break;
		case NETOBJTYPE_PICKUP:
		case NETOBJTYPE_DDNETPICKUP:
			m_Current.m_vPickups.emplace_back(pItem->Key(), ExtractPickupInfo(Type, pObject, nullptr));
			break;
		case NETOBJTYPE_LASER:
		case NETOBJTYPE_DDNETLASER:
			m_Current.m_vLasers.push_back(ExtractLaserInfo(Type, pObject, nullptr, nullptr));
			break;
		}
	}
	std::sort(m_Current.m_vPickups.begin(), m_Current.m_vPickups.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
}

void CDDFileViewer::OnDemoPlayerMessage(void *pData, int Size)
{
	// Only replay geometry enters this view. Demo chat and game events stay isolated.
}

const CNetObj_Character &CDDFileViewer::PreviousCharacter(int Id) const
{
	const auto &Current = *m_Current.m_aCharacters[Id];
	const auto &Previous = m_Previous.m_aCharacters[Id];
	if(Previous && distance(vec2(Previous->m_X, Previous->m_Y), vec2(Current.m_X, Current.m_Y)) <= 128.0f)
		return *Previous;
	return Current;
}

vec2 CDDFileViewer::CharacterPosition(int Id) const
{
	const auto &Current = *m_Current.m_aCharacters[Id];
	const auto &Previous = PreviousCharacter(Id);
	return mix(vec2(Previous.m_X, Previous.m_Y), vec2(Current.m_X, Current.m_Y), std::clamp(m_pPlayer->Info()->m_IntraTick, 0.0f, 1.0f));
}

int CDDFileViewer::RecordedPlayer() const
{
	if(m_ArchiveRunIndex >= 0 && m_aArchiveRuns[m_ArchiveRunIndex].m_Camera >= 0)
		return m_aArchiveRuns[m_ArchiveRunIndex].m_Camera;
	return m_Current.m_LocalId;
}

void CDDFileViewer::FindStartPosition()
{
	using Clock = std::chrono::steady_clock;
	const auto SliceEnd = Clock::now() + std::chrono::milliseconds(3);
	do
	{
		const int Id = RecordedPlayer();
		const auto *pInfo = m_pPlayer->BaseInfo();
		if(Id >= 0 && m_Current.m_aCharacters[Id])
		{
			const auto &Character = *m_Current.m_aCharacters[Id];
			const vec2 Offset = vec2(Character.m_X, Character.m_Y) - *m_EntryPosition;
			const float Distance = length_squared(Offset);
			if(Distance < m_BestPositionDistance)
			{
				m_BestPositionDistance = Distance;
				m_BestPositionTick = pInfo->m_CurrentTick;
			}
		}
		if(m_BestPositionDistance == 0.0f || Clock::now() >= m_PositionDeadline || !m_pPlayer->ReadNextTick())
		{
			m_EntryPosition.reset();
			const int WantedTick = std::max(pInfo->m_FirstTick, m_BestPositionTick - SERVER_TICK_SPEED);
			m_Current = {};
			m_Previous = {};
			if(!m_pPlayer->SetPos(WantedTick))
			{
				Close();
				GameClient()->m_Menus.PopupWarning(Localize("Viewer"), Localize("Could not seek in the demo."), Localize("Ok"), std::chrono::nanoseconds::zero());
				return;
			}
			m_StartedNearPosition = WantedTick > pInfo->m_FirstTick;
			m_pPlayer->Unpause();
			log_info("ddfile/viewer", "position search finished: matched=%d, start offset=%d ticks", m_BestPositionTick >= 0, WantedTick - pInfo->m_FirstTick);
			return;
		}
	} while(Clock::now() < SliceEnd);
}

void CDDFileViewer::OnRender()
{
	if(!Active())
		return;
	const CScreenRect SavedScreen = Graphics()->GetScreen();
	if(m_pPlayer && !m_EntryPosition)
		RenderDemoScene();
	RenderPlaybackUi();
	Graphics()->MapScreen(SavedScreen);
}

void CDDFileViewer::RenderDemoScene()
{
	int Focus = RecordedPlayer();
	if(Focus < 0 || !m_Current.m_aCharacters[Focus])
	{
		Focus = -1;
		for(int Id = 0; Id < MAX_CLIENTS && Focus == -1; ++Id)
			if(m_Current.m_aCharacters[Id])
				Focus = Id;
	}
	const vec2 Center = Focus < 0 ? GameClient()->m_Camera.m_Center : CharacterPosition(Focus);
	const auto &Playback = *m_pPlayer->Info();
	const float Intra = std::clamp(Playback.m_IntraTick, 0.0f, 1.0f);
	const float Tick = mix((float)Playback.m_PreviousTick, (float)Playback.m_Info.m_CurrentTick, Intra);
	constexpr float TickSpeed = static_cast<float>(SERVER_TICK_SPEED);
	const float Time = std::max(0.0f, Tick - Playback.m_Info.m_FirstTick) / TickSpeed;
	const float MapSeconds = (Tick - m_Current.m_RoundStartTick.value_or(Playback.m_Info.m_FirstTick)) / TickSpeed;
	const auto MapTime = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<float>(MapSeconds));
	GameClient()->m_MapLayersBackground.RenderAt(Center, 1.0f, MapTime);
	const CScreenRect Screen = Graphics()->MapScreenToWorld(Center.x, Center.y, 100.0f, 100.0f, 100.0f, 0.0f, 0.0f, Graphics()->ScreenAspect(), 1.0f);
	Graphics()->MapScreen(Screen);
	auto &Items = GameClient()->m_Items;
	for(const auto &[Id, Projectile] : m_Current.m_vProjectiles)
		Items.RenderRecordedProjectile(Projectile, Id, Screen, Tick);
	for(const auto &[Id, Pickup] : m_Current.m_vPickups)
	{
		const auto &Previous = m_Previous.m_vPickups;
		const auto It = std::lower_bound(Previous.begin(), Previous.end(), Id, [](const auto &Item, int Key) { return Item.first < Key; });
		const auto Pos = It != Previous.end() && It->first == Id ? mix(It->second.m_Pos, Pickup.m_Pos, Intra) : Pickup.m_Pos;
		if(Screen.Inside(Pos))
			Items.RenderRecordedPickup(Pickup, Pos, Time);
	}
	for(const auto &Laser : m_Current.m_vLasers)
		Items.RenderRecordedLaser(Laser, Screen, Tick);

	auto &Players = GameClient()->m_Players;
	std::vector<std::pair<int, CTeeRenderInfo>> vTees;
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		if(!m_Current.m_aCharacters[Id])
			continue;
		const auto &Character = *m_Current.m_aCharacters[Id];
		const auto &Appearance = m_Current.m_aAppearance[Id];
		auto &RenderInfo = vTees.emplace_back(Id, CTeeRenderInfo{}).second;
		RenderInfo.Apply(GameClient()->m_Skins.Find(Appearance.m_aSkin));
		RenderInfo.ApplyColors(Appearance.m_CustomColors, Appearance.m_BodyColor, Appearance.m_FeetColor);
		RenderInfo.m_Size = 64.0f;
		if(Appearance.m_Frozen)
			RenderInfo.m_TeeRenderFlags |= TEE_NO_WEAPON;
		if(g_Config.m_ClShowNinja && (Appearance.m_Frozen || Character.m_Weapon == WEAPON_NINJA))
		{
			RenderInfo.ApplySkin(Players.NinjaTeeRenderInfo()->TeeRenderInfo());
			RenderInfo.ApplyColors(false, 0, 0);
		}
	}
	for(const auto &[Id, RenderInfo] : vTees)
	{
		const auto &Character = *m_Current.m_aCharacters[Id];
		if(Character.m_HookState <= 0)
			continue;
		vec2 HookPos(Character.m_HookX, Character.m_HookY);
		const int Hooked = Character.m_HookedPlayer;
		if(Hooked >= 0 && Hooked < MAX_CLIENTS && m_Current.m_aCharacters[Hooked])
			HookPos = CharacterPosition(Hooked);
		else
		{
			const auto &Previous = PreviousCharacter(Id);
			if(Previous.m_HookState > 0 && Previous.m_HookedPlayer == Hooked)
				HookPos = mix(vec2(Previous.m_HookX, Previous.m_HookY), HookPos, Intra);
		}
		Players.RenderRecordedHook(Screen, RenderInfo, CharacterPosition(Id), HookPos);
	}
	for(const auto &[Id, RenderInfo] : vTees)
	{
		const auto &Character = *m_Current.m_aCharacters[Id];
		const float AttackTime = std::max(0.0f, Tick - Character.m_AttackTick) / TickSpeed;
		Players.RenderRecordedTee(Screen, PreviousCharacter(Id), Character, RenderInfo, Intra, AttackTime, m_Current.m_aAppearance[Id].m_Inactive);
	}
	Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	Graphics()->QuadsSetRotation(0);
	GameClient()->m_MapLayersForeground.RenderAt(Center, 1.0f, MapTime);
}

void CDDFileViewer::RenderPlaybackUi()
{
	Ui()->MapScreen();
	Ui()->StartCheck();
	Ui()->SetMouseSlow(false);
	Ui()->Update();
	bool Return;
	auto &Menus = GameClient()->m_Menus;
	CUIRect Screen = *Ui()->Screen();
	if(m_pPlayer && !m_EntryPosition)
	{
		Return = Menus.RenderDemoPlayer(Screen, *m_pPlayer, true);
		if(!Return && m_ArchiveRunIndex >= 0)
			RenderArchiveLinks();
		if(!Return && m_StartedNearPosition)
		{
			const char *pLabel = Localize("Started near your position");
			const float Width = TextRender()->TextWidth(9.0f, pLabel) + 12.0f;
			Graphics()->DrawRect(10.0f, 10.0f, Width, 20.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.7f), IGraphics::CORNER_ALL, 4.0f);
			TextRender()->Text(16.0f, 15.0f, 9.0f, pLabel);
		}
	}
	else
	{
		Screen.Draw(ColorRGBA(0.07f, 0.08f, 0.10f, 1.0f), IGraphics::CORNER_NONE, 0.0f);
		const char *pStatus = m_pPlayer ? Localize("Finding your position in the demo…") :
						 m_ArchiveRunIndex < 0 ? Localize("Finding a demo in the DDFile archive…") : Localize("Downloading the demo…");
		Ui()->DoLabel(&Screen, pStatus, 14.0f, TEXTALIGN_MC);
		CUIRect Button;
		Screen.Margin(10.0f, &Button);
		Button.HSplitBottom(24.0f, nullptr, &Button);
		Button.VSplitRight(100.0f, nullptr, &Button);
		static CButtonContainer s_Return;
		Return = Menus.DoButton_Menu(&s_Return, Localize("Return (Esc)"), 0, &Button);
	}
	Ui()->RenderPopupMenus();
	GameClient()->m_Tooltips.OnRender();
	RenderTools()->RenderCursor(Ui()->MousePos(), 24.0f);
	Ui()->FinishCheck();
	Ui()->ClearHotkeys();
	if(Return)
		Close();
}

void CDDFileViewer::RenderArchiveLinks()
{
	const auto &Run = m_aArchiveRuns[m_ArchiveRunIndex];
	CUIRect Remaining, Button;
	Ui()->Screen()->Margin(10.0f, &Remaining);
	Remaining.HSplitTop(24.0f, &Remaining, nullptr);
	const float Width = std::min(105.0f, (Remaining.w - 15.0f) / 3.0f);
	auto DrawLink = [&](CButtonContainer &Id, const char *pLabel, const std::string &Url) {
		if(Url.empty())
			return;
		Remaining.VSplitRight(Width, &Remaining, &Button);
		Remaining.VSplitRight(5.0f, &Remaining, nullptr);
		if(GameClient()->m_Menus.DoButton_Menu(&Id, pLabel, 0, &Button))
			Client()->ViewLink(Url.c_str());
	};
	static CButtonContainer s_Archive, s_Original, s_Comparison;
	DrawLink(s_Comparison, Localize("Comparison"), Run.m_Comparison);
	DrawLink(s_Original, Localize("DDNet original"), std::string("https://ddnet.org/watch/?uuid=") + Run.m_aId);
	DrawLink(s_Archive, Localize("Player demos"), Run.m_Archive);
}
