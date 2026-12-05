#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

class CCharacterCreateDialog : public CDialogEx
{
    DECLARE_DYNAMIC(CCharacterCreateDialog)

public:
    CCharacterCreateDialog(CWnd* pParent = nullptr);
    virtual ~CCharacterCreateDialog();

    enum { IDD = IDD_CHARACTER_CREATE_DIALOG };

    CString m_charName;
    int m_selectedClass;

protected:
    virtual void DoDataExchange(CDataExchange* pDX);
    virtual BOOL OnInitDialog();
    afx_msg void OnBnClickedCreate();
    afx_msg void OnCbnSelchangeClassCombo();
    DECLARE_MESSAGE_MAP()

private:
    CComboBox m_classCombo;
    CEdit m_nameEdit;
    CStatic m_classDesc;
    CStatic m_classPreview;
};
