#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

class CLeaderboardDialog : public CDialogEx
{
    DECLARE_DYNAMIC(CLeaderboardDialog)

public:
    CLeaderboardDialog(CWnd* pParent = nullptr);
    virtual ~CLeaderboardDialog();

    enum { IDD = IDD_LEADERBOARD_DIALOG };

protected:
    virtual void DoDataExchange(CDataExchange* pDX);
    virtual BOOL OnInitDialog();
    afx_msg void OnBnClickedRefresh();
    afx_msg HBRUSH OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor);
    DECLARE_MESSAGE_MAP()

private:
    CListCtrl m_leaderboardList;
    CButton m_refreshBtn;
    CBrush m_bgBrush;

    void RefreshLeaderboard();
};
