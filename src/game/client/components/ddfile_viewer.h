#ifndef GAME_CLIENT_COMPONENTS_DDFILE_VIEWER_H
#define GAME_CLIENT_COMPONENTS_DDFILE_VIEWER_H

#include <base/vmath.h>

#include <engine/shared/demo.h>
#include <engine/shared/uuid_manager.h>

#include <generated/protocol.h>

#include <game/client/component.h>
#include <game/client/laser_data.h>
#include <game/client/pickup_data.h>
#include <game/client/projectile_data.h>

#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class IHttpRequest;

class CDDFileViewer : public CComponent, private CDemoPlayer::IListener
{
	struct CAppearance
	{
		char m_aSkin[MAX_SKIN_LENGTH] = "default";
		bool m_CustomColors = false;
		int m_BodyColor = 0;
		int m_FeetColor = 0;
		bool m_Frozen = false;
		bool m_Inactive = false;
	};

	struct CFrame
	{
		std::array<std::optional<CNetObj_Character>, MAX_CLIENTS> m_aCharacters;
		std::array<CAppearance, MAX_CLIENTS> m_aAppearance;
		std::vector<std::pair<int, CProjectileData>> m_vProjectiles;
		std::vector<std::pair<int, CPickupData>> m_vPickups;
		std::vector<CLaserData> m_vLasers;
		int m_LocalId = -1;
		std::optional<int> m_RoundStartTick;
	};

	struct CArchiveRun
	{
		char m_aId[UUID_MAXSTRSIZE] = "";
		int m_Camera = -1;
		std::string m_Archive;
		std::string m_Comparison;
	};

	CSnapshotDelta m_Delta;
	CNetObjHandler m_NetObjects;
	std::unique_ptr<CDemoPlayer> m_pPlayer;
	CFrame m_Current;
	CFrame m_Previous;
	std::shared_ptr<IHttpRequest> m_pArchiveRequest;
	std::array<CArchiveRun, 2> m_aArchiveRuns;
	int m_ArchiveRunCount = 0;
	int m_ArchiveRunIndex = -1;
	char m_aTemporaryDemo[IO_MAX_PATH_LENGTH] = "";
	std::optional<vec2> m_EntryPosition;
	std::chrono::steady_clock::time_point m_PositionDeadline;
	int m_BestPositionTick = -1;
	float m_BestPositionDistance = 0.0f;
	bool m_StartedNearPosition = false;

	const char *PlayLocal(const char *pPath, int StorageType);
	void FetchArchive();
	int ReadArchiveResponse(const IHttpRequest &Request);
	void StartDownload();
	void UpdateArchive();
	void RemoveTemporaryDemo();
	int RecordedPlayer() const;
	void FindStartPosition();
	void RenderDemoScene();
	void RenderPlaybackUi();
	void RenderArchiveLinks();
	void OnDemoPlayerSnapshot(void *pData, int Size) override;
	void OnDemoPlayerMessage(void *pData, int Size) override;
	const CNetObj_Character &PreviousCharacter(int Id) const;
	vec2 CharacterPosition(int Id) const;
	void ReleaseGameInput();

public:
	int Sizeof() const override { return sizeof(*this); }
	bool Active() const { return m_pPlayer != nullptr || m_pArchiveRequest != nullptr; }
	const char *Open(const char *pPath);
	void Close();
	void OnInit() override;
	void OnReset() override { Close(); }
	void OnMapLoad() override { Close(); }
	void OnShutdown() override { Close(); }
	void OnUpdate() override;
	void OnRender() override;
	bool OnInput(const IInput::CEvent &Event) override;
	bool OnCursorMove(float x, float y, IInput::ECursorType CursorType) override;
	bool OnTouchState(std::vector<IInput::CTouchFingerState> &vTouchFingerStates) override { return Active(); }
};

#endif
