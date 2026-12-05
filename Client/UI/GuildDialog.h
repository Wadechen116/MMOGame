#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

class CGuildDialog : public CDialogEx
{
    DECLARE_DYNAMIC(CGuildDialog)

public:
    CGuildDialog(CWnd* pParent = nullptr);
    virtual ~CGuildDialog();

    // Refresh after applying a server guild snapshot on the UI thread.
    void RefreshGuildInfo();

    enum { IDD = IDD_GUILD_DIALOG };

protected:
    virtual void DoDataExchange(CDataExchange* pDX);
    virtual BOOL OnInitDialog();
    afx_msg void OnBnClickedCreateGuild();
    afx_msg void OnBnClickedLeaveGuild();
    afx_msg void OnLvnItemchangedList(NMHDR *pNMHDR, LRESULT *pResult);
    afx_msg HBRUSH OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor);
    DECLARE_MESSAGE_MAP()

private:
    CEdit m_guildNameEdit;
    CButton m_createBtn;
    CButton m_leaveBtn;
    CListCtrl m_memberList;
    CStatic m_guildInfo;
    CBrush m_bgBrush;

    void RefreshMembers();
    CString GetRankName(GuildRank rank);
};
