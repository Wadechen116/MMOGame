#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

class CChatDialog : public CDialogEx
{
    DECLARE_DYNAMIC(CChatDialog)

public:
    CChatDialog(CWnd* pParent = nullptr);
    virtual ~CChatDialog();

    enum { IDD = IDD_CHAT_DIALOG };

protected:
    virtual void DoDataExchange(CDataExchange* pDX);
    virtual BOOL OnInitDialog();
    afx_msg void OnBnClickedSend();
    afx_msg void OnCbnSelchangeChannel();
    afx_msg HBRUSH OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor);
    DECLARE_MESSAGE_MAP()

private:
    CEdit m_chatHistory;
    CEdit m_chatInput;
    CComboBox m_channelCombo;
    CButton m_sendBtn;
    int m_selectedChannel;
    CBrush m_bgBrush;
};
