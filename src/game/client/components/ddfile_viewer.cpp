#include "ddfile_viewer.h"

#include <base/log.h>
#include <base/mem.h>
#include <base/process.h>
#include <base/time.h>

#include <engine/external/json-parser/json.h>
#include <engine/graphics.h>
#include <engine/http.h>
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
#include <ctime>
#include <string_view>
#include <utility>

namespace
{
constexpr const char *VIEWER_API = "https://ddfile.tw/api/viewer";
constexpr const char *VIEWER_CACHE = "ddfile-viewer";
constexpr int64_t MAX_DEMO_BYTES = 64 * 1024 * 1024;
constexpr float MAX_POSITION_DISTANCE = 3.0f * 32.0f;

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
	CNetObjHandler Handler;
	for(int Type = 0; Type < NUM_NETOBJTYPES; ++Type)
		m_Delta.SetStaticsize(Type, Handler.GetObjSize(Type));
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
	if(Event.m_Flags & IInput::FLAG_PRESS)
	{
		if(Event.m_Key == KEY_ESCAPE)
		{
			Close();
			return true;
		}
		if(m_pPlayer && !m_EntryPosition && Event.m_Key == KEY_SPACE)
		{
			if(m_pPlayer->BaseInfo()->m_Paused)
				m_pPlayer->Unpause();
			else
				m_pPlayer->Pause();
		}
		else if(m_pPlayer && !m_EntryPosition && (Event.m_Key == KEY_LEFT || Event.m_Key == KEY_RIGHT))
			m_pPlayer->SeekTime(Event.m_Key == KEY_LEFT ? -5.0f : 5.0f);
		else if(m_pPlayer && !m_EntryPosition && Event.m_Key == KEY_HOME)
		{
			if(m_pPlayer->SetPos(m_pPlayer->BaseInfo()->m_FirstTick))
			{
				m_StartedNearPosition = false;
				m_pPlayer->Unpause();
			}
		}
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
	if(!m_pPlayer || m_EntryPosition)
	{
		Ui()->MapScreen();
		CUIRect Screen = *Ui()->Screen();
		Screen.Draw(ColorRGBA(0.07f, 0.08f, 0.10f, 1.0f), IGraphics::CORNER_NONE, 0.0f);
		const char *pStatus = m_pPlayer ? Localize("Finding your position in the demo…") :
						 m_ArchiveRunIndex < 0 ? Localize("Finding a demo in the DDFile archive…") : Localize("Downloading the demo…");
		Ui()->DoLabel(&Screen, pStatus, 14.0f, TEXTALIGN_MC);
		RenderToolbar();
		Graphics()->MapScreen(SavedScreen);
		return;
	}
	int Focus = RecordedPlayer();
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
	str_format(aStatus, sizeof(aStatus), "Viewer   %d / %d s   |   Space: pause   Arrows: seek   Home: start",
		std::max(0, pInfo->m_CurrentTick - pInfo->m_FirstTick) / SERVER_TICK_SPEED,
		std::max(0, pInfo->m_LastTick - pInfo->m_FirstTick) / SERVER_TICK_SPEED);
	const float StatusWidth = TextRender()->TextWidth(9.0f, aStatus) + 12.0f;
	Graphics()->DrawRect(10.0f, 10.0f, StatusWidth, 20.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.7f), IGraphics::CORNER_ALL, 4.0f);
	TextRender()->Text(16.0f, 15.0f, 9.0f, aStatus);
	if(m_StartedNearPosition)
	{
		const char *pLabel = Localize("Started near your position");
		const float Width = TextRender()->TextWidth(8.0f, pLabel) + 12.0f;
		Graphics()->DrawRect(10.0f, 35.0f, Width, 16.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.7f), IGraphics::CORNER_ALL, 4.0f);
		TextRender()->Text(16.0f, 39.0f, 8.0f, pLabel);
	}
	RenderToolbar();
	Graphics()->MapScreen(SavedScreen);
}

void CDDFileViewer::RenderToolbar()
{
	Ui()->StartCheck();
	Ui()->Update();
	CUIRect Bar, Remaining, Button;
	Ui()->Screen()->HSplitBottom(38.0f, nullptr, &Bar);
	Bar.Draw(ColorRGBA(0.05f, 0.06f, 0.07f, 0.88f), IGraphics::CORNER_NONE, 0.0f);
	Bar.Margin(7.0f, &Remaining);
	Remaining.VSplitRight(72.0f, &Remaining, &Button);
	static CButtonContainer s_Return;
	auto &Menus = GameClient()->m_Menus;
	const bool Return = Menus.DoButton_Menu(&s_Return, Localize("Return (Esc)"), 0, &Button);
	if(m_pPlayer && !m_EntryPosition && m_ArchiveRunIndex >= 0)
	{
		const auto &Run = m_aArchiveRuns[m_ArchiveRunIndex];
		const float Width = std::min(105.0f, (Remaining.w - 15.0f) / 3.0f);
		auto DrawLink = [&](CButtonContainer &Id, const char *pLabel, const std::string &Url) {
			if(Url.empty())
				return;
			Remaining.VSplitLeft(Width, &Button, &Remaining);
			Remaining.VSplitLeft(5.0f, nullptr, &Remaining);
			if(Menus.DoButton_Menu(&Id, pLabel, 0, &Button))
				Client()->ViewLink(Url.c_str());
		};
		static CButtonContainer s_Archive, s_Original, s_Comparison;
		DrawLink(s_Archive, Localize("Player demos"), Run.m_Archive);
		DrawLink(s_Original, Localize("DDNet original"), std::string("https://ddnet.org/watch/?uuid=") + Run.m_aId);
		DrawLink(s_Comparison, Localize("Comparison"), Run.m_Comparison);
	}
	RenderTools()->RenderCursor(Ui()->MousePos(), 24.0f);
	Ui()->FinishCheck();
	Ui()->ClearHotkeys();
	if(Return)
		Close();
}
