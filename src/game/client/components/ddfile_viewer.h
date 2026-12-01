#ifndef GAME_CLIENT_COMPONENTS_DDFILE_VIEWER_H
#define GAME_CLIENT_COMPONENTS_DDFILE_VIEWER_H

#include <base/vmath.h>

#include <engine/shared/demo.h>

#include <generated/protocol.h>

#include <game/client/component.h>

#include <array>
#include <memory>
#include <optional>

class CDDFileViewer : public CComponent, private CDemoPlayer::IListener
{
	struct CFrame
	{
		std::array<std::optional<CNetObj_Character>, MAX_CLIENTS> m_aCharacters;
		int m_LocalId = -1;
	};

	CSnapshotDelta m_Delta;
	std::unique_ptr<CDemoPlayer> m_pPlayer;
	CFrame m_Current;
	CFrame m_Previous;

	void OnDemoPlayerSnapshot(void *pData, int Size) override;
	void OnDemoPlayerMessage(void *pData, int Size) override;
	vec2 CharacterPosition(int Id) const;
	void ReleaseGameInput();

public:
	int Sizeof() const override { return sizeof(*this); }
	bool Active() const { return m_pPlayer != nullptr; }
	const char *Open(const char *pPath);
	void Close();
	void OnInit() override;
	void OnReset() override { Close(); }
	void OnMapLoad() override { Close(); }
	void OnShutdown() override { Close(); }
	void OnUpdate() override;
	void OnRender() override;
	bool OnInput(const IInput::CEvent &Event) override;
	bool OnCursorMove(float x, float y, IInput::ECursorType CursorType) override { return Active(); }
	bool OnTouchState(std::vector<IInput::CTouchFingerState> &vTouchFingerStates) override { return Active(); }
};

#endif
