#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include <GameTypes.h>
#include "../Network/NetworkClient.h"
#include "GameState.h"
#include "../UI/LoginDialog.h"
#include "../UI/CharacterCreateDialog.h"
#include "../UI/ChatDialog.h"
#include "../UI/InventoryDialog.h"
#include "../UI/GuildDialog.h"
#include "../UI/LeaderboardDialog.h"
#include "../View/GameView.h"

class CMMOGameApp : public CWinApp
{
public:
    CMMOGameApp();

    virtual BOOL InitInstance();
    virtual int ExitInstance();

    afx_msg void OnAppAbout();
    DECLARE_MESSAGE_MAP()

private:
    CFrameWnd* m_pMainFrame;
    CLoginDialog* m_pLoginDialog;
    CChatDialog* m_pChatDialog;
    CInventoryDialog* m_pInventoryDialog;
    CGuildDialog* m_pGuildDialog;
    CLeaderboardDialog* m_pLeaderboardDialog;
    CMenu* m_pMainMenu;
    CGameView* m_pGameView;

    void SetupNetworkHandlers();
    void CreateMainMenu();
    void ShowGameWindows();
};

extern CMMOGameApp theApp;
