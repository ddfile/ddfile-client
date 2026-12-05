/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "menus_start.h"

#include <algorithm>

#include <engine/client/updater.h>
#include <engine/font_icons.h>
#include <engine/graphics.h>
#include <engine/keys.h>
#include <engine/serverbrowser.h>
#include <engine/shared/config.h>
#include <engine/textrender.h>

#include <generated/client_data.h>

// bestclient
#include <game/client/bc_menu_badges.h>
#include <game/client/components/bestclient/version.h>
// bestclient
#include <game/client/gameclient.h>
#include <game/client/ui.h>
#include <game/localization.h>
#include <game/version.h>

#if defined(CONF_PLATFORM_ANDROID)
#include <android/android_main.h>
#endif

void CMenusStart::RenderStartMenu(CUIRect MainView)
{
	GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_START);

	const float Rounding = 10.0f;
	const float VMargin = MainView.w / 2 - 190.0f;
	const float ExtMenuBottomOffset = 40.0f;

	CUIRect Button;
	int NewPage = -1;

	const auto SetIconMode = [&]() {
		TextRender()->SetFontPreset(EFontPreset::ICON_FONT);
		TextRender()->SetRenderFlags(ETextRenderFlags::TEXT_RENDER_FLAG_ONLY_ADVANCE_WIDTH | ETextRenderFlags::TEXT_RENDER_FLAG_NO_X_BEARING | ETextRenderFlags::TEXT_RENDER_FLAG_NO_Y_BEARING | ETextRenderFlags::TEXT_RENDER_FLAG_NO_PIXEL_ALIGNMENT | ETextRenderFlags::TEXT_RENDER_FLAG_NO_OVERSIZE);
	};
	const auto ResetIconMode = [&]() {
		TextRender()->SetRenderFlags(0);
		TextRender()->SetFontPreset(EFontPreset::DEFAULT_FONT);
	};

	CUIRect ExtMenu;
	MainView.VSplitLeft(30.0f, nullptr, &ExtMenu);
	ExtMenu.VSplitLeft(100.0f, &ExtMenu, nullptr);
	ExtMenu.HSplitBottom(ExtMenuBottomOffset, &ExtMenu, nullptr);

	ExtMenu.HSplitBottom(20.0f, &ExtMenu, &Button);
	static CButtonContainer s_DiscordButton;
	if(GameClient()->m_Menus.DoButton_Menu(&s_DiscordButton, BcLocalize("Discord"), 0, &Button, BUTTONFLAG_LEFT, nullptr, IGraphics::CORNER_ALL, 5.0f, 0.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f))) // bestclient
		Client()->ViewLink("https://discord.gg/bestclient");

	ExtMenu.HSplitBottom(5.0f, &ExtMenu, nullptr);
	ExtMenu.HSplitBottom(20.0f, &ExtMenu, &Button);
	static CButtonContainer s_TelegramButton;
	if(GameClient()->m_Menus.DoButton_Menu(&s_TelegramButton, BcLocalize("Telegram"), 0, &Button, BUTTONFLAG_LEFT, nullptr, IGraphics::CORNER_ALL, 5.0f, 0.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f))) // bestclient
		Client()->ViewLink("https://t.me/bestddnet");


	// bestclient
	ExtMenu.HSplitBottom(5.0f, &ExtMenu, nullptr);
	ExtMenu.HSplitBottom(20.0f, &ExtMenu, &Button);
	static CButtonContainer s_TryLightButton;
	if(GameClient()->m_Menus.DoButton_Menu(&s_TryLightButton, BcLocalize("Try Light"), 0, &Button, BUTTONFLAG_LEFT, nullptr, IGraphics::CORNER_ALL, 5.0f, 0.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f)))
		Client()->ViewLink("https://github.com/BestProjectTeam/BestClient-Light");
	{
		BcMenuBadges::SBadge CornerNew = BcMenuBadges::New;
		CornerNew.m_FontSize = 8.0f;
		CornerNew.m_Rounding = 3.0f;
		CUIRect NewBadge;
		NewBadge.h = 11.0f;
		NewBadge.w = TextRender()->TextWidth(CornerNew.m_FontSize, CornerNew.m_pText) + 8.0f;
		NewBadge.x = Button.x + Button.w - NewBadge.w + 2.0f;
		NewBadge.y = Button.y - 4.0f;
		BcMenuBadges::DrawAt(Graphics(), Ui(), TextRender(), NewBadge, CornerNew);
	}
	// bestclient

	constexpr float LogoH = 103.0f;
	constexpr float LogoGap = 30.0f;
	constexpr float ButtonH = 40.0f;
	constexpr float ButtonGap = 5.0f;
	constexpr int MenuButtonCount = 5;
	const float ButtonsH = MenuButtonCount * ButtonH + (MenuButtonCount - 1) * ButtonGap;
	const float TotalBlockH = LogoH + LogoGap + ButtonsH;

	CUIRect Menu;
	MainView.VMargin(VMargin, &Menu);

	const float BlockStartY = MainView.y + (MainView.h - TotalBlockH) / 2.0f - 50.0f;

	{
		constexpr float TitleSize = 33.0f;
		const float TitleY = BlockStartY + 20.0f;
		constexpr float LogoWidth = 87.0f;
		constexpr float LogoGap = 12.0f;
		// The play glyph is the dot of the dotless i in the wordmark.
		constexpr const char *pWordmark = "File V\u0131ewer";
		const float PrefixWidth = TextRender()->TextWidth(TitleSize, "DD");
		const float TitleWidth = PrefixWidth + TextRender()->TextWidth(TitleSize, pWordmark);
		const float LogoX = MainView.x + (MainView.w - LogoWidth - LogoGap - TitleWidth) * 0.5f;
		const float TextX = LogoX + LogoWidth + LogoGap;

		Graphics()->TextureSet(g_pData->m_aImages[IMAGE_BANNER].m_Id);
		Graphics()->QuadsBegin();
		Graphics()->SetColor(1, 1, 1, 1);
		// Crop the transparent padding around the mascot.
		Graphics()->QuadsSetSubset(0.15f, 0.18f, 0.83f, 0.81f);
		IGraphics::CQuadItem QuadItem(LogoX, BlockStartY + 8.0f, LogoWidth, LogoWidth * 0.63f / 0.68f);
		Graphics()->QuadsDrawTL(&QuadItem, 1);
		Graphics()->QuadsEnd();

		TextRender()->TextColor(1.0f, 0.63f, 0.25f, 1.0f);
		TextRender()->Text(TextX, TitleY, TitleSize, "DD", -1.0f);
		TextRender()->TextColor(TextRender()->DefaultTextColor());
		TextRender()->Text(TextX + PrefixWidth, TitleY, TitleSize, pWordmark, -1.0f);

		constexpr float DotSize = 7.5f;
		constexpr float DotOutlineSize = 11.5f;
		const float DotX = TextX + PrefixWidth + TextRender()->TextWidth(TitleSize, "File V\u0131") - TextRender()->TextWidth(TitleSize, "\u0131") * 0.5f;
		const CUIRect Dot{DotX - DotOutlineSize * 0.5f, TitleY + TitleSize * 0.21f - DotOutlineSize * 0.5f, DotOutlineSize, DotOutlineSize};
		SetIconMode();
		// Use a wider silhouette so the tiny glyph has the same outline as the title.
		const ColorRGBA OutlineColor = TextRender()->GetTextOutlineColor();
		TextRender()->TextOutlineColor(0.0f, 0.0f, 0.0f, 0.0f);
		TextRender()->TextColor(OutlineColor);
		Ui()->DoLabel(&Dot, FontIcon::PLAY, DotOutlineSize, TEXTALIGN_MC);
		TextRender()->TextColor(TextRender()->DefaultTextColor());
		Ui()->DoLabel(&Dot, FontIcon::PLAY, DotSize, TEXTALIGN_MC);
		TextRender()->TextOutlineColor(OutlineColor);
		ResetIconMode();

		char aBaseVersion[128];
		str_format(aBaseVersion, sizeof(aBaseVersion), "%s %s", Localize("Based on BestClient"), BESTCLIENT_VERSION);
		TextRender()->TextColor(0.89f, 0.90f, 0.93f, 1.0f);
		TextRender()->Text(TextX, BlockStartY + 57.0f, 13.0f, aBaseVersion, -1.0f);
		TextRender()->TextColor(TextRender()->DefaultTextColor());
	}

	const auto ScaleButtonRect = [](const CUIRect &Base, float Scale) -> CUIRect {
		CUIRect Out = Base;
		Out.w *= Scale;
		Out.h *= Scale;
		Out.x = Base.x + (Base.w - Out.w) * 0.5f;
		Out.y = Base.y + (Base.h - Out.h) * 0.5f;
		return Out;
	};

	CUIRect aMenuButtons[MenuButtonCount];
	{
		float Y = BlockStartY + LogoH + LogoGap;
		for(int i = 0; i < MenuButtonCount; ++i)
		{
			aMenuButtons[i] = {Menu.x, Y, Menu.w, ButtonH};
			Y += ButtonH + ButtonGap;
		}
	}

	static float s_aMenuButtonScale[MenuButtonCount] = {};
	static bool s_MenuButtonScaleInit = false;
	if(!s_MenuButtonScaleInit)
	{
		for(int i = 0; i < MenuButtonCount; ++i)
			s_aMenuButtonScale[i] = 1.0f;
		s_MenuButtonScaleInit = true;
	}

	{
		const bool AnimEnabled = g_Config.m_BcMainMenuAnimation != 0;
		int HoveredIndex = -1;
		if(AnimEnabled)
		{
			for(int i = 0; i < MenuButtonCount; ++i)
			{
				const CUIRect Scaled = ScaleButtonRect(aMenuButtons[i], s_aMenuButtonScale[i]);
				if(Ui()->MouseHovered(&Scaled))
				{
					HoveredIndex = i;
					break;
				}
			}
		}
		const bool AnyHovered = HoveredIndex != -1;
		const float HoverScale = 1.08f;
		const float OtherScale = 0.94f;
		const float Speed = (float)g_Config.m_BcMainMenuAnimationSpeed;
		const float Blend = AnimEnabled ? std::clamp(Client()->RenderFrameTime() * Speed, 0.0f, 1.0f) : 1.0f;
		for(int i = 0; i < MenuButtonCount; ++i)
		{
			const float Target = (AnimEnabled && AnyHovered) ? (i == HoveredIndex ? HoverScale : OtherScale) : 1.0f;
			s_aMenuButtonScale[i] += (Target - s_aMenuButtonScale[i]) * Blend;
		}
	}

	{
		CUIRect ScaledButton = ScaleButtonRect(aMenuButtons[0], s_aMenuButtonScale[0]);
		static CButtonContainer s_PlayButton;
		if((GameClient()->m_Menus.DoButton_MenuEx(&s_PlayButton, Localize("Play", "Start menu"), 0, &ScaledButton, BUTTONFLAG_LEFT, g_Config.m_ClShowStartMenuImages ? "play_game" : nullptr, IGraphics::CORNER_ALL, Rounding, 0.5f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f), true) || Ui()->ConsumeHotkey(CUi::HOTKEY_ENTER) || CheckHotKey(KEY_P)))
			NewPage = g_Config.m_UiPage >= CMenus::PAGE_INTERNET && g_Config.m_UiPage <= CMenus::PAGE_FAVORITE_COMMUNITY_5 ? g_Config.m_UiPage : CMenus::PAGE_INTERNET;
	}

	{
		CUIRect ScaledButton = ScaleButtonRect(aMenuButtons[1], s_aMenuButtonScale[1]);
		static CButtonContainer s_DemoButton;
		if((GameClient()->m_Menus.DoButton_MenuEx(&s_DemoButton, Localize("Demos"), 0, &ScaledButton, BUTTONFLAG_LEFT, g_Config.m_ClShowStartMenuImages ? "demos" : nullptr, IGraphics::CORNER_ALL, Rounding, 0.5f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f), true) || CheckHotKey(KEY_D)))
			NewPage = CMenus::PAGE_DEMOS;
	}

	{
		CUIRect ScaledButton = ScaleButtonRect(aMenuButtons[2], s_aMenuButtonScale[2]);
		static CButtonContainer s_MapEditorButton;
		if((GameClient()->m_Menus.DoButton_MenuEx(&s_MapEditorButton, Localize("Editor"), 0, &ScaledButton, BUTTONFLAG_LEFT, g_Config.m_ClShowStartMenuImages ? "editor" : nullptr, IGraphics::CORNER_ALL, Rounding, 0.5f, GameClient()->Editor()->HasUnsavedData() ? ColorRGBA(0.0f, 1.0f, 0.0f, 0.25f) : ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f), true) || CheckHotKey(KEY_E)))
		{
			g_Config.m_ClEditor = 1;
			Input()->MouseModeRelative();
		}
	}

	{
		CUIRect ScaledButton = ScaleButtonRect(aMenuButtons[3], s_aMenuButtonScale[3]);
		static CButtonContainer s_LocalServerButton;
		const bool LocalServerRunning = GameClient()->m_LocalServer.IsServerRunning();
		if((GameClient()->m_Menus.DoButton_MenuEx(&s_LocalServerButton, LocalServerRunning ? Localize("Stop server") : Localize("Run server"), 0, &ScaledButton, BUTTONFLAG_LEFT, g_Config.m_ClShowStartMenuImages ? "local_server" : nullptr, IGraphics::CORNER_ALL, Rounding, 0.5f, LocalServerRunning ? ColorRGBA(0.0f, 1.0f, 0.0f, 0.25f) : ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f), true) || (CheckHotKey(KEY_R) && Input()->KeyPress(KEY_R))))
		{
			if(LocalServerRunning)
				GameClient()->m_LocalServer.KillServer();
			else
				GameClient()->m_LocalServer.RunServer({});
		}
	}

	const CUIRect SettingsButton = aMenuButtons[4];
	{
		CUIRect ScaledButton = ScaleButtonRect(aMenuButtons[4], s_aMenuButtonScale[4]);
		static CButtonContainer s_SettingsButton;
		if(GameClient()->m_Menus.DoButton_MenuEx(&s_SettingsButton, Localize("Settings"), 0, &ScaledButton, BUTTONFLAG_LEFT, g_Config.m_ClShowStartMenuImages ? "settings" : nullptr, IGraphics::CORNER_ALL, Rounding, 0.5f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f), true) || CheckHotKey(KEY_S))
			NewPage = CMenus::PAGE_SETTINGS;
	}

	CUIRect ReleaseVersion;
	CUIRect Header = MainView;
	Header.HSplitTop(15.0f, &ReleaseVersion, &Header);
	ReleaseVersion.VSplitRight(40.0f, &ReleaseVersion, nullptr);
	char aTBuf[64];
	str_format(aTBuf, sizeof(aTBuf), "v%s", CLIENT_RELEASE_VERSION);
	Ui()->DoLabel(&ReleaseVersion, aTBuf, 14.0f, TEXTALIGN_MR);
#if defined(CONF_FAMILY_WINDOWS)
	using EUpdate = CDDFileUpdate::EState;
	m_DDFileUpdate.Tick(*Http());
	const EUpdate UpdateState = m_DDFileUpdate.State();
	CUIRect UpdateStatus;
	Header.HSplitTop(15.0f, &UpdateStatus, nullptr);
	UpdateStatus.VSplitRight(40.0f, &UpdateStatus, nullptr);
	char aUpdateStatus[96] = "";
	if(UpdateState == EUpdate::CURRENT)
		str_copy(aUpdateStatus, Localize("(On Latest)"));
	else if(UpdateState == EUpdate::CHECKING)
		str_copy(aUpdateStatus, Localize("(Fetching Update Info)"));
	if(aUpdateStatus[0])
	{
		TextRender()->TextColor(0.87f, 0.87f, 0.89f, 1.0f);
		Ui()->DoLabel(&UpdateStatus, aUpdateStatus, 14.0f, TEXTALIGN_MR);
		TextRender()->TextColor(TextRender()->DefaultTextColor());
	}
	if(Ui()->MouseHovered(&ReleaseVersion))
		Ui()->SetHotItem(&m_DDFileUpdate);
	GameClient()->m_Tooltips.DoToolTip(&m_DDFileUpdate, &ReleaseVersion, m_DDFileUpdate.BuildInfo());
#endif

	#if defined(CONF_FAMILY_WINDOWS)
	CUIRect VersionUpdate = SettingsButton;
	VersionUpdate.y += SettingsButton.h + ButtonGap;
	VersionUpdate.h = 20.0f;
	CUIRect UpdateButton;
	VersionUpdate.VSplitRight(153.0f, &VersionUpdate, &UpdateButton);
	static CButtonContainer s_DDFileUpdateButton;
	auto UpdateAction = [&](const char *pLabel) {
		return GameClient()->m_Menus.DoButton_Menu(&s_DDFileUpdateButton, pLabel, 0, &UpdateButton, BUTTONFLAG_LEFT, nullptr, IGraphics::CORNER_ALL, 5.0f, 0.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f));
	};
	char aNotice[192] = "";
	if(UpdateState == EUpdate::AVAILABLE)
	{
		str_format(aNotice, sizeof(aNotice), Localize("Update %s available"), m_DDFileUpdate.Version().c_str());
		if(UpdateAction(Localize("Update now")))
			m_DDFileUpdate.Start(*Http());
	}
	else if(UpdateState == EUpdate::READY)
	{
		str_copy(aNotice, Localize("Update ready"));
		if(!GameClient()->Editor()->HasUnsavedData() && Client()->State() == IClient::STATE_OFFLINE)
		{
			if(UpdateAction(Localize("Restart")) && m_DDFileUpdate.PrepareRestart())
				Client()->Restart();
		}
		else
			Ui()->DoLabel(&UpdateButton, Localize("Restart when ready"), 11.0f, TEXTALIGN_MR);
	}
	else if(UpdateState == EUpdate::DOWNLOADING)
	{
		str_copy(aNotice, Localize("Downloading update…"));
		Ui()->RenderProgressBar(UpdateButton, m_DDFileUpdate.Progress() / 100.0f);
	}
	else if(UpdateState == EUpdate::STAGING)
		str_copy(aNotice, Localize("Preparing update…"));
	else if(UpdateState == EUpdate::FAILED)
	{
		str_copy(aNotice, Localize("Update failed"));
		if(UpdateAction(Localize("Check for updates")))
			m_DDFileUpdate.Retry(*Http());
	}
#if defined(DDFILE_UPDATE_FEED)
	else if(UpdateState == EUpdate::UNAVAILABLE && UpdateAction(Localize("Check for updates")))
		m_DDFileUpdate.Retry(*Http());
#endif
	if(aNotice[0])
	{
		const auto OldColor = TextRender()->GetTextColor();
		if(UpdateState == EUpdate::AVAILABLE || UpdateState == EUpdate::FAILED)
			TextRender()->TextColor(1.0f, 0.4f, 0.4f, 1.0f);
		Ui()->DoLabel(&VersionUpdate, aNotice, 14.0f, TEXTALIGN_ML);
		TextRender()->TextColor(OldColor);
	}
#endif

	{
		CUIRect QuitArea;
		MainView.VMargin(VMargin, &QuitArea);
		QuitArea.HSplitBottom(25.0f, &QuitArea, nullptr);
		QuitArea.HSplitBottom(40.0f, &QuitArea, &Button);
		CUIRect QuitButton = Button;
		QuitButton.w = QuitButton.h;
		QuitButton.x += (Button.w - QuitButton.w) / 2.0f;
		static CButtonContainer s_QuitButton;
		bool UsedEscape = false;
		SetIconMode();
		if(GameClient()->m_Menus.DoButton_Menu(&s_QuitButton, FontIcon::POWER_OFF, 0, &QuitButton, BUTTONFLAG_LEFT, nullptr, IGraphics::CORNER_ALL, Rounding, 0.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.25f)) || (UsedEscape = Ui()->ConsumeHotkey(CUi::HOTKEY_ESCAPE)) || CheckHotKey(KEY_Q))
		{
			ResetIconMode();
			if(g_Config.m_BcConfirmQuit || UsedEscape || GameClient()->Editor()->HasUnsavedData() || (GameClient()->CurrentRaceTime() / 60 >= g_Config.m_ClConfirmQuitTime && g_Config.m_ClConfirmQuitTime >= 0))
				GameClient()->m_Menus.ShowQuitPopup();
			else
				Client()->Quit();
		}
		ResetIconMode();
	}

	{
		CUIRect ConsoleButton;
		MainView.HSplitBottom(45.0f, nullptr, &ConsoleButton);
		ConsoleButton.VSplitRight(40.0f, &ConsoleButton, nullptr);
		ConsoleButton.HSplitTop(20.0f, &ConsoleButton, nullptr);
		ConsoleButton.VSplitRight(40.0f, nullptr, &ConsoleButton);

		static CButtonContainer s_ConsoleButton;
		SetIconMode();
		if(GameClient()->m_Menus.DoButton_Menu(&s_ConsoleButton, FontIcon::TERMINAL, 0, &ConsoleButton, BUTTONFLAG_LEFT, nullptr, IGraphics::CORNER_ALL, 5.0f, 0.0f, ColorRGBA(0.0f, 0.0f, 0.0f, 0.1f)))
			GameClient()->m_GameConsole.Toggle(CGameConsole::CONSOLETYPE_LOCAL);
		ResetIconMode();
	}

	if(NewPage != -1)
	{
		GameClient()->m_Menus.SetShowStart(false);
		GameClient()->m_Menus.SetMenuPage(NewPage);
	}
}

bool CMenusStart::CheckHotKey(int Key) const
{
	return !Input()->ShiftIsPressed() && !Input()->ModifierIsPressed() && !Input()->AltIsPressed() &&
	       Input()->KeyPress(Key) &&
	       !GameClient()->m_GameConsole.IsActive();
}
