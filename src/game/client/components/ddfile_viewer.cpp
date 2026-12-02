#include "ddfile_viewer.h"

#include <base/io.h>
#include <base/fs.h>
#include <base/log.h>
#include <base/process.h>
#include <base/secure.h>
#include <base/time.h>

#include <engine/external/json-parser/json.h>
#include <engine/graphics.h>
#include <engine/http.h>
#include <engine/shared/config.h>
#include <engine/shared/packer.h>
#include <engine/storage.h>
#include <engine/textrender.h>

#include <generated/client_data.h>

#include <game/client/gameclient.h>
#include <game/client/ui.h>
#include <game/gamecore.h>
#include <game/localization.h>
#include <game/version.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <string_view>
#include <utility>

namespace
{
constexpr const char *VIEWER_API = "https://ddfile.tw/api/viewer";
constexpr const char *PLAYER_DEMOS_API = "https://ddfile.tw/api/viewer-player-demos";
constexpr const char *VIEWER_CONNECT_API = "https://ddfile.tw/api/viewer-connect";
constexpr const char *VIEWER_CACHE = "ddfile-viewer";
constexpr int64_t MAX_DEMO_BYTES = 64 * 1024 * 1024;
constexpr float MAX_POSITION_DISTANCE = 3.0f * 32.0f;
// Stay within the exact float range used by world rendering and collision.
constexpr int MAX_SCENE_COORDINATE = 1 << 23;

int BoardPlace(const json_value &Value)
{
	if(Value.type != json_integer || Value.u.integer < 0 || Value.u.integer > 1000000000)
		return -1;
	return Value.u.integer;
}
}

struct CDDFileViewer::CReplayMap
{
	std::unique_ptr<IMap> m_pMap = CreateMap();
	CLayers m_Layers;
	CMapImages m_Images;
	CEnvelopeState m_Envelope;
	CMapRenderer m_Background;
	CMapRenderer m_Foreground;

	void Render(ERenderType Type, vec2 Center, float Zoom, std::chrono::nanoseconds Time)
	{
		CRenderLayerParams Params{};
		Params.m_RenderType = Type;
		Params.m_Center = Center;
		Params.m_Zoom = Zoom;
		Params.m_TileAndQuadBuffering = true;
		Params.m_RenderTileBorder = true;
		m_Envelope.SetRecordedTime(Time);
		(Type == RENDERTYPE_BACKGROUND ? m_Background : m_Foreground).Render(Params);
	}
};

CDDFileViewer::CDDFileViewer() = default;
CDDFileViewer::~CDDFileViewer() = default;

void CDDFileViewer::OnInit()
{
	for(int Type = 0; Type < NUM_NETOBJTYPES; ++Type)
		m_Delta.SetStaticsize(Type, m_NetObjects.GetObjSize(Type));
	Storage()->ListDirectoryInfo(IStorage::TYPE_SAVE, VIEWER_CACHE, [](const CFsFileInfo *pInfo, int IsDir, int Type, void *pUser) {
		if(!IsDir && pInfo->m_TimeModified > 0 && pInfo->m_TimeModified < std::time(nullptr) - 24 * 60 * 60 &&
			str_startswith(pInfo->m_pName, "preview-") &&
			(str_endswith(pInfo->m_pName, ".demo") || str_endswith(pInfo->m_pName, ".tmp") ||
				(str_startswith(pInfo->m_pName, "preview-map-") && str_endswith(pInfo->m_pName, ".map"))))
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
	m_ViewerPosition = m_EntryPosition;
	m_ArchiveOpen = true;
	SelectArchive(g_Config.m_ClDdfileViewerSource);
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
	if(str_comp(Map.m_aName, GameClient()->Map()->BaseName()) != 0)
		return Localize("The demo is for a different map.");

	// The demo decoder owns its snapshots. Preserve the regular demo editor's markers.
	const int SliceBegin = g_Config.m_ClDemoSliceBegin;
	const int SliceEnd = g_Config.m_ClDemoSliceEnd;
	const int Result = pPlayer->Load(Storage(), Console(), pPath, StorageType);
	g_Config.m_ClDemoSliceBegin = SliceBegin;
	g_Config.m_ClDemoSliceEnd = SliceEnd;
	if(Result != 0)
		return Localize("Could not open the demo.");
	const CMapInfo &LoadedMap = *pPlayer->GetMapInfo();
	if(pPlayer->IsSixup() || LoadedMap.m_Sha256 != Map.m_Sha256 || LoadedMap.m_Crc != Map.m_Crc ||
		LoadedMap.m_Size != Map.m_Size || str_comp(LoadedMap.m_aName, Map.m_aName) != 0)
	{
		pPlayer->Stop();
		return Localize("The demo changed before it could be opened.");
	}
	if(!Map.m_Sha256 || *Map.m_Sha256 != GameClient()->Map()->Sha256())
	{
		if(!LoadReplayMap(*pPlayer, Map))
		{
			pPlayer->Stop();
			return Localize("The map version from this demo is unavailable.");
		}
		m_EntryPosition.reset();
	}

	m_Current = {};
	m_Previous = {};
	m_pPlayer = std::move(pPlayer);
	m_pPlayer->SetListener(this);
	m_pPlayer->Play();
	if(!m_pPlayer->IsPlaying())
	{
		m_pPlayer.reset();
		ReleaseReplayMap();
		return Localize("The demo contains no playable frames.");
	}
	if(!m_pReplayParticles)
	{
		m_pReplayParticles = std::make_unique<CParticles>(true);
		m_pReplayParticles->OnInterfacesInit(GameClient());
		m_pReplayParticles->OnInit();
		m_pReplayEffects = std::make_unique<CEffects>(m_pReplayParticles.get());
		m_pReplayEffects->OnInterfacesInit(GameClient());
	}
	ResetReplayEffects();
	GameClient()->m_Sounds.SetViewerAudioActive(true);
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

bool CDDFileViewer::LoadReplayMap(CDemoPlayer &Player, const CMapInfo &MapInfo)
{
	if(!MapInfo.m_Size || MapInfo.m_Size > MAX_DEMO_BYTES)
		return false;
	const std::unique_ptr<unsigned char, decltype(&std::free)> pData(Player.GetMapData(Storage()), std::free);
	if(!pData || (MapInfo.m_Sha256 && sha256(pData.get(), MapInfo.m_Size) != *MapInfo.m_Sha256))
		return false;
	Storage()->CreateFolder(VIEWER_CACHE, IStorage::TYPE_SAVE);
	str_format(m_aTemporaryMap, sizeof(m_aTemporaryMap), "%s/preview-map-%d-%lld.map", VIEWER_CACHE, process_id(), (long long)time_get());
	const IOHANDLE File = Storage()->OpenFile(m_aTemporaryMap, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
	{
		m_aTemporaryMap[0] = '\0';
		return false;
	}
	const bool Written = io_write(File, pData.get(), MapInfo.m_Size) == MapInfo.m_Size;
	const bool Closed = io_close(File) == 0;
	auto pReplayMap = std::make_unique<CReplayMap>();
	if(!Written || !Closed || !pReplayMap->m_pMap->Load(MapInfo.m_aName, Storage(), m_aTemporaryMap, IStorage::TYPE_SAVE) ||
		pReplayMap->m_pMap->Crc() != MapInfo.m_Crc)
	{
		pReplayMap.reset();
		ReleaseReplayMap();
		return false;
	}
	pReplayMap->m_Layers.Init(pReplayMap->m_pMap.get(), false, true);
	pReplayMap->m_Images.OnInterfacesInit(GameClient());
	pReplayMap->m_Images.LoadBackground(&pReplayMap->m_Layers, pReplayMap->m_pMap.get());
	pReplayMap->m_Envelope = CEnvelopeState(pReplayMap->m_pMap.get(), false);
	pReplayMap->m_Background.OnInit(Graphics(), TextRender(), RenderMap());
	pReplayMap->m_Background.Load(RENDERTYPE_BACKGROUND, &pReplayMap->m_Layers, &pReplayMap->m_Images, &pReplayMap->m_Envelope, std::nullopt);
	pReplayMap->m_Foreground.OnInit(Graphics(), TextRender(), RenderMap());
	pReplayMap->m_Foreground.Load(RENDERTYPE_FOREGROUND, &pReplayMap->m_Layers, &pReplayMap->m_Images, &pReplayMap->m_Envelope, std::nullopt);
	m_pReplayMap = std::move(pReplayMap);
	log_info("ddfile/viewer", "using the map embedded in the replay");
	return true;
}

void CDDFileViewer::ReleaseReplayMap()
{
	if(m_pReplayMap)
	{
		m_pReplayMap->m_Foreground.Clear();
		m_pReplayMap->m_Background.Clear();
		m_pReplayMap->m_Images.Unload();
		m_pReplayMap.reset();
	}
	if(m_aTemporaryMap[0])
	{
		Storage()->RemoveFile(m_aTemporaryMap, IStorage::TYPE_SAVE);
		m_aTemporaryMap[0] = '\0';
	}
}

void CDDFileViewer::FetchArchive()
{
	char aMap[MAX_MAP_LENGTH * 3 + 1];
	EscapeUrl(aMap, GameClient()->Map()->BaseName());
	char aUrl[512];
	str_format(aUrl, sizeof(aUrl), "%s?map=%s&boards=1", m_Source == 0 ? VIEWER_API : PLAYER_DEMOS_API, aMap);
	m_pArchiveRequest = HttpGet(aUrl);
	AddArchiveAuthorization(*m_pArchiveRequest);
	m_pArchiveRequest->Timeout(CTimeout{4000, 12000, 0, 0});
	m_pArchiveRequest->MaxResponseSize(16 * 1024);
	m_pArchiveRequest->FailOnErrorStatus(false);
	Http()->Run(m_pArchiveRequest);
	GameClient()->m_Menus.SetActive(false);
	ReleaseGameInput();
}

void CDDFileViewer::SelectArchive(int Source)
{
	if(m_pArchiveRequest)
		m_pArchiveRequest->Abort();
	m_pArchiveRequest.reset();
	StopPlayback();
	m_Source = Source;
	g_Config.m_ClDdfileViewerSource = Source;
	m_ArchiveRunCount = 0;
	m_ArchiveRunIndex = -1;
	m_NextRunIndex = -1;
	m_ShowPlayerDemos = false;
	m_EntryPosition = m_ViewerPosition;
	m_pArchiveError = nullptr;
	GameClient()->m_Menus.SetActive(false);
	ReleaseGameInput();
	if(Source == 0 || !m_LoginTicket.empty())
		FetchArchive();
}

void CDDFileViewer::AddArchiveAuthorization(IHttpRequest &Request)
{
	if(m_Source == 1 && !m_LoginTicket.empty())
		Request.Header(("Authorization: Bearer " + m_LoginTicket).c_str());
}

void CDDFileViewer::StartLogin()
{
	if(m_aLoginProof[0])
		return;
	SHA256_DIGEST Random;
	secure_random_fill(Random.data, sizeof(Random.data));
	sha256_str(Random, m_aLoginProof, sizeof(m_aLoginProof));
	char aChallenge[SHA256_MAXSTRSIZE];
	sha256_str(sha256(m_aLoginProof, sizeof(m_aLoginProof) - 1), aChallenge, sizeof(aChallenge));
	str_copy(m_aLoginCode, aChallenge);
	char aUrl[256];
	str_format(aUrl, sizeof(aUrl), "%s?request=%s", VIEWER_CONNECT_API, aChallenge);
	m_pArchiveError = nullptr;
	if(!Client()->ViewLink(aUrl))
	{
		CancelLogin();
		m_pArchiveError = Localize("Could not open the browser.");
		return;
	}
	m_NextLoginPoll = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	m_LoginDeadline = m_NextLoginPoll + std::chrono::minutes(4);
}

void CDDFileViewer::CancelLogin()
{
	if(m_pLoginRequest)
		m_pLoginRequest->Abort();
	m_pLoginRequest.reset();
	m_aLoginProof[0] = '\0';
	m_aLoginCode[0] = '\0';
}

void CDDFileViewer::UpdateLogin()
{
	if(!m_aLoginProof[0])
		return;
	const auto Now = std::chrono::steady_clock::now();
	if(Now >= m_LoginDeadline)
	{
		CancelLogin();
		if(m_ArchiveOpen && m_Source == 1)
			m_pArchiveError = Localize("Sign-in timed out. Try again.");
		return;
	}
	if(m_pLoginRequest)
	{
		if(!m_pLoginRequest->Done())
			return;
		const auto pRequest = std::exchange(m_pLoginRequest, nullptr);
		if(pRequest->State() == EHttpState::DONE && pRequest->StatusCode() == 200)
		{
			const std::unique_ptr<json_value, decltype(&json_value_free)> pJson(pRequest->ResultJson(), json_value_free);
			if(pJson)
			{
				const json_value &Ticket = (*pJson)["ticket"];
				if(Ticket.type == json_string && Ticket.u.string.length > 0 && Ticket.u.string.length < 2048 &&
					std::string_view(Ticket.u.string.ptr, Ticket.u.string.length).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") == std::string_view::npos)
				{
					m_LoginTicket.assign(Ticket.u.string.ptr, Ticket.u.string.length);
					CancelLogin();
					if(m_ArchiveOpen && m_Source == 1 && Client()->State() == IClient::STATE_ONLINE)
						FetchArchive();
					return;
				}
			}
		}
		m_NextLoginPoll = Now + std::chrono::seconds(4);
	}
	if(Now < m_NextLoginPoll)
		return;
	char aBody[128];
	str_format(aBody, sizeof(aBody), "{\"proof\":\"%s\"}", m_aLoginProof);
	m_pLoginRequest = HttpPostJson(VIEWER_CONNECT_API, aBody);
	m_pLoginRequest->MaxResponseSize(4096);
	m_pLoginRequest->Timeout(CTimeout{4000, 8000, 0, 0});
	m_pLoginRequest->FailOnErrorStatus(false);
	Http()->Run(m_pLoginRequest);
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
		if(Id.type != json_string)
			continue;
		if(m_Source == 1)
		{
			SHA256_DIGEST Digest;
			const json_value &Name = Run["name"];
			if(Id.u.string.length != SHA256_MAXSTRSIZE - 1 || sha256_from_str(&Digest, Id.u.string.ptr) != 0 || Name.type != json_string)
				continue;
			auto &Entry = m_aArchiveRuns[Count++];
			Entry = CArchiveRun{};
			sha256_str(Digest, Entry.m_aId, sizeof(Entry.m_aId));
			str_copy(Entry.m_aName, Name.u.string.ptr);
			continue;
		}
		CUuid Uuid;
		if(Id.u.string.length != UUID_MAXSTRSIZE - 1 || ParseUuid(&Uuid, Id) != 0)
			continue;
		auto &Entry = m_aArchiveRuns[Count++];
		FormatUuid(Uuid, Entry.m_aId, sizeof(Entry.m_aId));
		const json_value &Camera = Run["camera"];
		Entry.m_Camera = Camera.type == json_integer && Camera.u.integer >= 0 && Camera.u.integer < MAX_CLIENTS ? (int)Camera.u.integer : -1;
		const json_value &Boards = Run["boards"];
		Entry.m_Rank = BoardPlace(Boards["rank"]);
		Entry.m_TeamRank = BoardPlace(Boards["team"]);
	}
	return Count;
}

void CDDFileViewer::StartDownload(int RunIndex)
{
	StopPlayback();
	m_ShowPlayerDemos = false;
	m_ArchiveRunIndex = RunIndex;
	m_EntryPosition = m_ViewerPosition;
	m_pArchiveError = nullptr;
	Storage()->CreateFolder(VIEWER_CACHE, IStorage::TYPE_SAVE);
	str_format(m_aTemporaryDemo, sizeof(m_aTemporaryDemo), "%s/preview-%d-%lld.demo", VIEWER_CACHE, process_id(), (long long)time_get());
	char aUrl[512];
	if(m_Source == 0)
		str_format(aUrl, sizeof(aUrl), "%s?run=%s", VIEWER_API, m_aArchiveRuns[m_ArchiveRunIndex].m_aId);
	else
	{
		char aMap[MAX_MAP_LENGTH * 3 + 1];
		EscapeUrl(aMap, GameClient()->Map()->BaseName());
		str_format(aUrl, sizeof(aUrl), "%s?map=%s&run=%s", PLAYER_DEMOS_API, aMap, m_aArchiveRuns[m_ArchiveRunIndex].m_aId);
	}
	m_pArchiveRequest = HttpGetFile(aUrl, Storage(), m_aTemporaryDemo, IStorage::TYPE_SAVE);
	AddArchiveAuthorization(*m_pArchiveRequest);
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

bool CDDFileViewer::ExportCut(const char *pPath, DEMOFUNC_FILTER pfnFilter, void *pUser)
{
	if(!CanExport())
		return false;
	CDemoEditor Editor;
	Editor.Init(&m_Delta, &m_Delta, Console(), Storage());
	return Editor.Slice(m_pPlayer->Filename(), pPath, m_SliceBegin, m_SliceEnd, pfnFilter, pUser);
}

void CDDFileViewer::UpdateArchive()
{
	if(!m_pArchiveRequest->Done())
		return;
	const auto pRequest = std::exchange(m_pArchiveRequest, nullptr);
	const int Status = pRequest->State() == EHttpState::DONE ? pRequest->StatusCode() : 0;
	const char *pError = m_Source == 0 ? Localize("The DDNet archive is temporarily unavailable.") : Localize("The DDFile archive is temporarily unavailable.");
	if(m_ArchiveRunIndex == -1)
	{
		if(Status == 200)
			m_ArchiveRunCount = ReadArchiveResponse(*pRequest);
		if(m_Source == 1 && Status == 200)
		{
			m_ShowPlayerDemos = m_ArchiveRunCount > 0;
			m_pArchiveError = m_ShowPlayerDemos ? nullptr : Localize("DDFile has no player demos for this map.");
			return;
		}
		if(m_ArchiveRunCount > 0)
		{
			int RunIndex = 0;
			if(g_Config.m_ClDdfileViewerTeamRank)
			{
				for(int Index = 0; Index < m_ArchiveRunCount; ++Index)
				{
					if(m_aArchiveRuns[Index].m_TeamRank >= 0)
					{
						RunIndex = Index;
						break;
					}
				}
			}
			StartDownload(RunIndex);
			return;
		}
		if(Status == 404)
			pError = Localize("DDNet has no public demo for this map.");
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
		else
			pRequest->OnValidation(false);
		RemoveTemporaryDemo();
	}
	if(m_Source == 1 && Status == 401)
	{
		m_LoginTicket.clear();
		pError = Localize("Sign in to DDFile to watch player demos.");
	}
	else if(m_Source == 1 && Status == 403)
		pError = Localize("This demo requires DDNet access on DDFile.");
	else if(m_Source == 1 && Status == 409)
	{
		m_LoginTicket.clear();
		pError = Localize("Refresh project access in your DDFile account, then sign in again.");
	}
	else if(m_Source == 1 && Status == 404)
		pError = Localize("This demo is no longer available.");
	else if(Status == 429 && m_Source == 0)
		pError = Localize("The DDNet archive is busy. Try again shortly.");
	m_pArchiveError = pError;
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

void CDDFileViewer::StopPlayback()
{
	if(m_pPlayer && m_pPlayer->IsPlaying())
		m_pPlayer->Stop();
	m_pPlayer.reset();
	m_SliceBegin = -1;
	m_SliceEnd = -1;
	ReleaseReplayMap();
	RemoveTemporaryDemo();
	ResetReplayEffects();
	GameClient()->m_Sounds.SetViewerAudioActive(false);
}

void CDDFileViewer::Close()
{
	if(!Active())
		return;
	if(m_pArchiveRequest)
		m_pArchiveRequest->Abort();
	m_pArchiveRequest.reset();
	StopPlayback();
	GameClient()->m_Menus.CloseViewerCutPopup();
	m_ArchiveOpen = false;
	m_ArchiveRunCount = 0;
	m_ArchiveRunIndex = -1;
	m_NextRunIndex = -1;
	m_NextSource = -1;
	m_ShowPlayerDemos = false;
	m_pArchiveError = nullptr;
	m_ViewerPosition.reset();
	m_EntryPosition.reset();
	Ui()->ClosePopupMenus();
	Ui()->SetHotItem(nullptr);
	Ui()->SetActiveItem(nullptr);
	Ui()->ClearHotkeys();
	ReleaseGameInput();
	log_info("ddfile/viewer", "closed on server tick %d (state %d)", Client()->GameTick(0), Client()->State());
}

void CDDFileViewer::OnUpdate()
{
	UpdateLogin();
	if(!Active())
		return;
	if(Client()->State() != IClient::STATE_ONLINE)
	{
		Close();
		return;
	}
	if(m_NextSource >= 0)
	{
		SelectArchive(std::exchange(m_NextSource, -1));
		return;
	}
	if(m_pArchiveRequest)
	{
		UpdateArchive();
		return;
	}
	if(m_NextRunIndex >= 0)
	{
		StartDownload(std::exchange(m_NextRunIndex, -1));
		return;
	}
	if(!m_pPlayer)
		return;
	if(m_EntryPosition)
	{
		FindStartPosition();
		return;
	}
	m_CollectReplayEvents = !m_pPlayer->BaseInfo()->m_Paused;
	m_pPlayer->Update();
	m_CollectReplayEvents = false;
	if(!m_pPlayer->IsPlaying())
		Close();
}

bool CDDFileViewer::OnInput(const IInput::CEvent &Event)
{
	if(!Active())
		return false;
	if((Event.m_Flags & IInput::FLAG_PRESS) && Event.m_Key == KEY_ESCAPE)
	{
		if(!GameClient()->m_Menus.CloseViewerCutPopup())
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
	ReadSnapshot(pData, Size, m_CollectReplayEvents);
}

void CDDFileViewer::OnDemoPlayerRepeatedSnapshot(void *pData, int Size)
{
	ReadSnapshot(pData, Size, false);
}

void CDDFileViewer::ReadSnapshot(void *pData, int Size, bool CollectEvents)
{
	const auto *pSnapshot = static_cast<const CSnapshot *>(pData);
	if(!pSnapshot->IsValid(Size))
		return;
	std::swap(m_Previous, m_Current);
	m_Current.m_aCharacters = {};
	m_Current.m_aAppearance = {};
	m_Current.m_aCameraInfo = {};
	m_Current.m_aAimTargets = {};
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
			{
				const auto &Character = *static_cast<const CNetObj_DDNetCharacter *>(pObject);
				Appearance.m_Frozen = Character.m_FreezeEnd != 0;
				m_Current.m_aAimTargets[Id] = vec2(Character.m_TargetX, Character.m_TargetY);
				break;
			}
			case NETOBJTYPE_DDNETSPECTATORINFO:
			{
				const auto &Camera = *static_cast<const CNetObj_DDNetSpectatorInfo *>(pObject);
				if(Camera.m_HasCameraInfo && Camera.m_Zoom > 0)
					m_Current.m_aCameraInfo[Id] = Camera;
				break;
			}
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
		default:
			if(CollectEvents)
				CaptureReplayEvent(Type, pObject);
			break;
		}
	}
	std::sort(m_Current.m_vPickups.begin(), m_Current.m_vPickups.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
}

void CDDFileViewer::OnDemoPlayerMessage(void *pData, int Size)
{
	if(!m_CollectReplayEvents)
		return;
	CUnpacker Unpacker;
	Unpacker.Reset(pData, Size);
	const int Header = Unpacker.GetInt();
	if(Unpacker.Error() || (Header & 1) || (Header >> 1) != NETMSGTYPE_SV_SOUNDGLOBAL)
		return;
	const auto *pSound = static_cast<const CNetMsg_Sv_SoundGlobal *>(m_NetObjects.SecureUnpackMsg(NETMSGTYPE_SV_SOUNDGLOBAL, &Unpacker));
	if(pSound)
		QueueReplayEvent(NETEVENTTYPE_SOUNDGLOBAL, vec2(0, 0), pSound->m_SoundId);
}

void CDDFileViewer::QueueReplayEvent(int Type, vec2 Pos, int Value)
{
	const int Tick = m_pPlayer->BaseInfo()->m_CurrentTick;
	if(Tick >= 0 && m_QueuedEvents.size() < 512 &&
		in_range(Pos.x, -static_cast<float>(MAX_SCENE_COORDINATE), static_cast<float>(MAX_SCENE_COORDINATE)) &&
		in_range(Pos.y, -static_cast<float>(MAX_SCENE_COORDINATE), static_cast<float>(MAX_SCENE_COORDINATE)))
		m_QueuedEvents.push_back({Tick, Type, Pos, Value});
}

void CDDFileViewer::CaptureReplayEvent(int Type, const void *pObject)
{
	switch(Type)
	{
	case NETEVENTTYPE_EXPLOSION:
	case NETEVENTTYPE_HAMMERHIT:
	case NETEVENTTYPE_SPAWN:
	case NETEVENTTYPE_BIRTHDAY:
	case NETEVENTTYPE_FINISH:
	{
		const auto &Event = *static_cast<const CNetEvent_Common *>(pObject);
		QueueReplayEvent(Type, vec2(Event.m_X, Event.m_Y));
		break;
	}
	case NETEVENTTYPE_DEATH:
	{
		const auto &Event = *static_cast<const CNetEvent_Death *>(pObject);
		QueueReplayEvent(Type, vec2(Event.m_X, Event.m_Y), Event.m_ClientId);
		break;
	}
	case NETEVENTTYPE_SOUNDWORLD:
	{
		const auto &Event = *static_cast<const CNetEvent_SoundWorld *>(pObject);
		QueueReplayEvent(Type, vec2(Event.m_X, Event.m_Y), Event.m_SoundId);
		break;
	}
	case NETEVENTTYPE_MAPSOUNDWORLD:
	{
		const auto &Event = *static_cast<const CNetEvent_MapSoundWorld *>(pObject);
		QueueReplayEvent(Type, vec2(Event.m_X, Event.m_Y), Event.m_SoundId);
		break;
	}
	}
}

void CDDFileViewer::StopReplayVoices()
{
	for(const auto &Voice : m_vReplayVoices)
		Sound()->StopVoice(Voice);
	m_vReplayVoices.clear();
}

void CDDFileViewer::ResetReplayEffects()
{
	m_QueuedEvents.clear();
	m_LastEffectTick.reset();
	StopReplayVoices();
	if(m_pReplayParticles)
		m_pReplayParticles->OnReset();
}

void CDDFileViewer::PlayReplayEvent(const CReplayEvent &Event, bool PlaySound)
{
	int WorldSound = -1;
	switch(Event.m_Type)
	{
	case NETEVENTTYPE_EXPLOSION: m_pReplayEffects->Explosion(Event.m_Pos, 1.0f); break;
	case NETEVENTTYPE_HAMMERHIT:
		m_pReplayEffects->HammerHit(Event.m_Pos, 1.0f, 0.0f);
		WorldSound = SOUND_HAMMER_HIT;
		break;
	case NETEVENTTYPE_SPAWN:
		m_pReplayEffects->PlayerSpawn(Event.m_Pos, 1.0f, 0.0f);
		WorldSound = SOUND_PLAYER_SPAWN;
		break;
	case NETEVENTTYPE_DEATH:
	{
		ColorRGBA Color(1.0f, 1.0f, 1.0f);
		if(in_range(Event.m_Value, MAX_CLIENTS - 1))
		{
			const auto &Appearance = m_Current.m_aAppearance[Event.m_Value];
			Color = Appearance.m_CustomColors ?
						color_cast<ColorRGBA>(ColorHSLA(Appearance.m_BodyColor).UnclampLighting(ColorHSLA::DARKEST_LGT)) :
						GameClient()->m_Skins.Find(Appearance.m_aSkin)->m_BloodColor;
		}
		m_pReplayEffects->PlayerDeath(Event.m_Pos, Color, 1.0f);
		break;
	}
	case NETEVENTTYPE_BIRTHDAY:
	case NETEVENTTYPE_FINISH:
		m_pReplayEffects->Confetti(Event.m_Pos, 1.0f);
		break;
	case NETEVENTTYPE_SOUNDWORLD: WorldSound = Event.m_Value; break;
	}

	if(!PlaySound)
		return;
	auto &Sounds = GameClient()->m_Sounds;
	ISound::CVoiceHandle Voice;
	if(Event.m_Type == NETEVENTTYPE_MAPSOUNDWORLD)
		Voice = GameClient()->m_MapSounds.PlayAt(CSounds::CHN_VIEWER_MAP, Event.m_Value, Event.m_Pos);
	else if(g_Config.m_SndGame)
	{
		if(Event.m_Type == NETEVENTTYPE_SOUNDGLOBAL)
			Voice = Sounds.Play(CSounds::CHN_VIEWER_GLOBAL, Event.m_Value, 1.0f);
		else if(WorldSound >= 0 &&
			(WorldSound != SOUND_GUN_FIRE || g_Config.m_SndGun) &&
			(WorldSound != SOUND_PLAYER_PAIN_LONG || g_Config.m_SndLongPain))
			Voice = Sounds.PlayAt(CSounds::CHN_VIEWER_WORLD, WorldSound, 1.0f, Event.m_Pos);
	}
	if(Voice.IsValid())
	{
		const size_t Index = Voice.Id();
		if(Index >= m_vReplayVoices.size())
			m_vReplayVoices.resize(Index + 1);
		m_vReplayVoices[Index] = Voice;
	}
}

void CDDFileViewer::RenderReplayEvents(vec2 Center, double Tick)
{
	constexpr double TickSpeed = static_cast<double>(SERVER_TICK_SPEED);
	GameClient()->m_Sounds.UpdateViewerAudio(Center);
	const bool Paused = m_pPlayer->BaseInfo()->m_Paused;
	if(Paused)
		StopReplayVoices();
	if(!m_LastEffectTick)
		m_LastEffectTick = m_QueuedEvents.empty() ? Tick : std::min(Tick, static_cast<double>(m_QueuedEvents.front().m_Tick));
	m_pReplayEffects->SetReplayClock(*m_LastEffectTick, Paused ? *m_LastEffectTick : Tick);
	auto Advance = [&](double Until) {
		if(Until > *m_LastEffectTick)
		{
			const double Seconds = (Until - *m_LastEffectTick) / TickSpeed;
			m_pReplayParticles->Update(static_cast<float>(std::min(Seconds, 2.0)));
			m_LastEffectTick = Until;
		}
	};
	while(!m_QueuedEvents.empty() && m_QueuedEvents.front().m_Tick <= Tick)
	{
		const auto Event = m_QueuedEvents.front();
		m_QueuedEvents.pop_front();
		const double Age = (Tick - Event.m_Tick) / TickSpeed;
		if(Age >= 2.0)
			continue;
		Advance(Event.m_Tick);
		PlayReplayEvent(Event, !Paused && Age < 0.2);
	}
	Advance(Tick);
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

int CDDFileViewer::ReplayFocus() const
{
	const int Recorded = RecordedPlayer();
	if(Recorded >= 0 && m_Current.m_aCharacters[Recorded])
		return Recorded;
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		if(m_Current.m_aCharacters[Id])
			return Id;
	return -1;
}

bool CDDFileViewer::CanUseAutoCamera() const
{
	const int Focus = ReplayFocus();
	return Focus >= 0 && m_Current.m_aCameraInfo[Focus].has_value();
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
	const int Focus = ReplayFocus();
	vec2 Center = Focus < 0 ? GameClient()->m_Camera.m_Center : CharacterPosition(Focus);
	const auto &Playback = *m_pPlayer->Info();
	const float Intra = std::clamp(Playback.m_IntraTick, 0.0f, 1.0f);
	float Zoom = 1.0f;
	if(m_AutoCamera && Focus >= 0 && m_Current.m_aCameraInfo[Focus])
	{
		const auto &Camera = *m_Current.m_aCameraInfo[Focus];
		const auto &Previous = m_Previous.m_aCameraInfo[Focus];
		const int PreviousZoom = Previous ? Previous->m_Zoom : Camera.m_Zoom;
		Zoom = std::clamp(mix((float)PreviousZoom, (float)Camera.m_Zoom, Intra) / 1000.0f, 0.1f, 20.0f);
		const auto Target = mix(m_Previous.m_aAimTargets[Focus], m_Current.m_aAimTargets[Focus], Intra);
		const float TargetLength = length(Target);
		if(TargetLength > 0.0001f)
		{
			const float Offset = std::max(TargetLength - Camera.m_Deadzone, 0.0f) * (Camera.m_FollowFactor / 100.0f);
			Center += normalize_pre_length(Target, TargetLength) * std::min(Offset, 350.0f * Zoom);
		}
	}
	const float Tick = mix((float)Playback.m_PreviousTick, (float)Playback.m_Info.m_CurrentTick, Intra);
	constexpr float TickSpeed = static_cast<float>(SERVER_TICK_SPEED);
	const float Time = std::max(0.0f, Tick - Playback.m_Info.m_FirstTick) / TickSpeed;
	const float MapSeconds = (Tick - m_Current.m_RoundStartTick.value_or(Playback.m_Info.m_FirstTick)) / TickSpeed;
	const auto MapTime = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<float>(MapSeconds));
	if(m_pReplayMap)
		m_pReplayMap->Render(RENDERTYPE_BACKGROUND, Center, Zoom, MapTime);
	else
		GameClient()->m_MapLayersBackground.RenderAt(Center, Zoom, MapTime);
	const CScreenRect Screen = Graphics()->MapScreenToWorld(Center.x, Center.y, 100.0f, 100.0f, 100.0f, 0.0f, 0.0f, Graphics()->ScreenAspect(), Zoom);
	Graphics()->MapScreen(Screen);
	RenderReplayEvents(Center, Tick);
	m_pReplayParticles->RenderGroup(CParticles::GROUP_PROJECTILE_TRAIL);
	auto &Items = GameClient()->m_Items;
	for(const auto &[Id, Projectile] : m_Current.m_vProjectiles)
		Items.RenderRecordedProjectile(Projectile, Id, Screen, Tick, *m_pReplayEffects);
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
		if(m_Current.m_aAppearance[Id].m_Frozen && Screen.Inside(CharacterPosition(Id)))
			m_pReplayEffects->FreezingFlakes(CharacterPosition(Id), vec2(32.0f, 32.0f), 1.0f);
	}
	Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	Graphics()->QuadsSetRotation(0);
	if(m_pReplayMap)
		m_pReplayMap->Render(RENDERTYPE_FOREGROUND, Center, Zoom, MapTime);
	else
		GameClient()->m_MapLayersForeground.RenderAt(Center, Zoom, MapTime);
	Graphics()->MapScreen(Screen);
	m_pReplayParticles->RenderGroup(CParticles::GROUP_EXPLOSIONS);
	m_pReplayParticles->RenderGroup(CParticles::GROUP_EXTRA);
	m_pReplayParticles->RenderGroup(CParticles::GROUP_GENERAL);
	Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	Graphics()->QuadsSetRotation(0);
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
	}
	else
	{
		Screen.Draw(ColorRGBA(0.07f, 0.08f, 0.10f, 1.0f), IGraphics::CORNER_NONE, 0.0f);
		if(m_Source == 1 && m_ShowPlayerDemos)
			RenderPlayerDemos(Screen);
		else
		{
			const char *pStatus = m_pArchiveError;
			char aLoginStatus[256];
			if(m_aLoginCode[0])
			{
				str_format(aLoginStatus, sizeof(aLoginStatus), Localize("Confirm code %s in your browser"), m_aLoginCode);
				pStatus = aLoginStatus;
			}
			else if(!pStatus)
			{
				if(m_pPlayer)
					pStatus = Localize("Loading replay…");
				else if(m_Source == 1 && m_LoginTicket.empty())
					pStatus = Localize("Sign in to DDFile to watch player demos.");
				else if(m_ArchiveRunIndex >= 0)
					pStatus = Localize("Downloading the demo…");
				else
					pStatus = m_Source == 0 ? Localize("Finding a DDNet demo…") : Localize("Finding DDFile demos…");
			}
			CUIRect Status;
			Screen.HSplitMid(&Status, nullptr);
			Status.HSplitBottom(24.0f, nullptr, &Status);
			Ui()->DoLabel(&Status, pStatus, 14.0f, TEXTALIGN_MC);
			if(m_Source == 1 && !m_aLoginCode[0] && !m_pArchiveRequest && !m_pPlayer)
			{
				CUIRect SignIn;
				Screen.HSplitMid(nullptr, &SignIn);
				SignIn.HSplitTop(9.0f, nullptr, &SignIn);
				SignIn.HSplitTop(22.0f, &SignIn, nullptr);
				SignIn.VMargin(std::max(0.0f, (SignIn.w - 165.0f) / 2), &SignIn);
				static CButtonContainer s_SignIn;
				const bool NeedsLogin = m_LoginTicket.empty();
				if(Menus.DoButton_Menu(&s_SignIn, NeedsLogin ? Localize("Sign in with DDFile") : Localize("Refresh demos"), 0, &SignIn))
				{
					if(NeedsLogin)
						StartLogin();
					else
						m_NextSource = 1;
				}
			}
		}
		CUIRect Button;
		Screen.Margin(10.0f, &Button);
		Button.HSplitBottom(24.0f, nullptr, &Button);
		CUIRect Actions;
		Button.VSplitRight(100.0f, &Actions, &Button);
		Actions.VSplitRight(8.0f, &Actions, nullptr);
		RenderArchiveControls(Actions);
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

void CDDFileViewer::RenderPlayerDemos(CUIRect Screen)
{
	CUIRect List;
	const float RowHeight = std::min(27.0f, (Screen.h - 62.0f) / (m_ArchiveRunCount + 1));
	const float Height = (m_ArchiveRunCount + 1) * RowHeight;
	Screen.HMargin((Screen.h - Height) / 2, &List);
	List.VMargin(std::max(12.0f, (List.w - 380.0f) / 2), &List);
	CUIRect Title;
	List.HSplitTop(RowHeight, &Title, &List);
	Ui()->DoLabel(&Title, Localize("DDFile player demos"), 14.0f, TEXTALIGN_MC);
	static CButtonContainer s_aPlayerRuns[8];
	for(int Index = 0; Index < m_ArchiveRunCount; ++Index)
	{
		CUIRect Row;
		List.HSplitTop(RowHeight, &Row, &List);
		Row.HSplitBottom(4.0f, &Row, nullptr);
		const char *pName = m_aArchiveRuns[Index].m_aName;
		if(GameClient()->m_Menus.DoButton_Menu(&s_aPlayerRuns[Index], pName, 0, &Row, BUTTONFLAG_LEFT, nullptr, IGraphics::CORNER_ALL, 4.0f, 0.52f))
			m_NextRunIndex = Index;
		GameClient()->m_Tooltips.DoToolTip(&s_aPlayerRuns[Index], &Row, pName);
	}
}

void CDDFileViewer::RenderArchiveControls(CUIRect &Area)
{
	if(!m_ArchiveOpen)
		return;
	static CButtonContainer s_aSources[2];
	for(int Source = 1; Source >= 0; --Source)
	{
		CUIRect Button;
		const char *pLabel = Source == 0 ? "DDNet" : "DDFile";
		const float Width = TextRender()->TextWidth(Area.h * 0.55f, pLabel) + 14.0f;
		if(Area.w < Width + 5.0f)
			return;
		Area.VSplitRight(Width, &Area, &Button);
		Area.VSplitRight(5.0f, &Area, nullptr);
		const auto OldColor = TextRender()->GetTextColor();
		TextRender()->TextColor(Source == 0 ? ColorRGBA(1.0f, 0.83f, 0.35f, 1.0f) : ColorRGBA(1.0f, 0.60f, 0.24f, 1.0f));
		if(GameClient()->m_Menus.DoButton_Menu(&s_aSources[Source], pLabel, Source == m_Source, &Button) && Source != m_Source)
			m_NextSource = Source;
		TextRender()->TextColor(OldColor);
	}
	if(m_Source == 1)
	{
		if(!m_pPlayer)
			return;
		static CButtonContainer s_PlayerDemos;
		const char *pLabel = Localize("Player demos");
		const float Width = TextRender()->TextWidth(Area.h * 0.55f, pLabel) + 14.0f;
		if(Area.w < Width + 5.0f)
			return;
		CUIRect Button;
		Area.VSplitRight(Width, &Area, &Button);
		Area.VSplitRight(5.0f, &Area, nullptr);
		if(GameClient()->m_Menus.DoButton_Menu(&s_PlayerDemos, pLabel, 0, &Button))
			m_NextSource = 1;
		return;
	}
	static CButtonContainer s_aRuns[2];
	for(int Index = m_ArchiveRunCount - 1; Index >= 0; --Index)
	{
		const CArchiveRun &Run = m_aArchiveRuns[Index];
		char aRank[64] = "";
		char aTeamRank[64] = "";
		if(Run.m_Rank > 0)
			str_format(aRank, sizeof(aRank), "%s #%d", Localize("Rank"), Run.m_Rank);
		else if(Run.m_Rank == 0)
			str_copy(aRank, Localize("Rank"));
		if(Run.m_TeamRank > 0)
			str_format(aTeamRank, sizeof(aTeamRank), "%s #%d", Localize("Teamrank"), Run.m_TeamRank);
		else if(Run.m_TeamRank == 0)
			str_copy(aTeamRank, Localize("Teamrank"));
		char aLabel[sizeof(aRank) + sizeof(aTeamRank) + 3];
		str_format(aLabel, sizeof(aLabel), "%s%s%s", aRank, aRank[0] && aTeamRank[0] ? " / " : "", aTeamRank);
		if(!aLabel[0])
			continue;
		CUIRect Button;
		const float Width = TextRender()->TextWidth(Area.h * 0.55f, aLabel) + 14.0f;
		if(Area.w < Width)
			break;
		Area.VSplitRight(Width, &Area, &Button);
		Area.VSplitRight(5.0f, &Area, nullptr);
		if(m_ArchiveRunCount == 1)
		{
			Ui()->DoLabel(&Button, aLabel, Button.h * 0.55f, TEXTALIGN_MC);
		}
		else if(GameClient()->m_Menus.DoButton_Menu(&s_aRuns[Index], aLabel, Index == m_ArchiveRunIndex, &Button) &&
			!m_pArchiveRequest && (Index != m_ArchiveRunIndex || m_pArchiveError))
		{
			g_Config.m_ClDdfileViewerTeamRank = Run.m_TeamRank >= 0;
			m_NextRunIndex = Index;
		}
	}
}
