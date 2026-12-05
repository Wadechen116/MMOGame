#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

class CLoginDialog : public CDialogEx
{
    DECLARE_DYNAMIC(CLoginDialog)

public:
    CLoginDialog(CWnd* pParent = nullptr);
    virtual ~CLoginDialog();

    enum { IDD = IDD_LOGIN_DIALOG };

    CString m_username;
    CString m_password;
    CString m_serverIp;
    bool m_isLogin;

protected:
    virtual void DoDataExchange(CDataExchange* pDX);
    afx_msg void OnBnClickedLogin();
    afx_msg void OnBnClickedRegister();
    afx_msg void OnBnClickedConnect();
    DECLARE_MESSAGE_MAP()

private:
    CEdit m_editUsername;
    CEdit m_editPassword;
    CEdit m_editServerIp;
    CButton m_btnLogin;
    CButton m_btnRegister;
    CStatic m_statusText;
    bool m_isConnected;
};
