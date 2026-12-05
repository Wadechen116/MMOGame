#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

class CInventoryDialog : public CDialogEx
{
    DECLARE_DYNAMIC(CInventoryDialog)

public:
    CInventoryDialog(CWnd* pParent = nullptr);
    virtual ~CInventoryDialog();

    enum { IDD = IDD_INVENTORY_DIALOG };

protected:
    virtual void DoDataExchange(CDataExchange* pDX);
    virtual BOOL OnInitDialog();
    afx_msg void OnBnClickedUseItem();
    afx_msg void OnBnClickedEquipItem();
    afx_msg void OnLvnItemchangedList(NMHDR *pNMHDR, LRESULT *pResult);
    afx_msg HBRUSH OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor);
    DECLARE_MESSAGE_MAP()

private:
    CListCtrl m_inventoryList;
    CButton m_useBtn;
    CButton m_equipBtn;
    CStatic m_itemInfo;
    int m_selectedIndex;
    CBrush m_bgBrush;

    void RefreshInventory();
    COLORREF GetRarityColor(uint8_t rarity);
    CString GetRarityName(uint8_t rarity);
    CString GetTypeName(uint8_t type);
};
