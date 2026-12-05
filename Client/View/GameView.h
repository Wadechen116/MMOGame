#pragma once

#include "pch.h"
#include <Protocol.h>
#include <Constants.h>
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

class CGameView : public CView
{
    DECLARE_DYNCREATE(CGameView)

public:
    CGameView();
    static CGameView* GetInstance();

    CDocument* GetDocument() const;

    void RenderGame(CDC* pDC, const CRect& rect);
    void HandleInput(UINT nChar, UINT nRepCnt, UINT nFlags);
    void HandleMouse(UINT nFlags, int x, int y);
    void Update();

protected:
    virtual void OnDraw(CDC* pDC);
    virtual BOOL PreCreateWindow(CREATESTRUCT& cs);
    afx_msg void OnKeyDown(UINT nChar, UINT nRepCnt, UINT nFlags);
    afx_msg void OnLButtonDown(UINT nFlags, CPoint point);
    afx_msg void OnRButtonDown(UINT nFlags, CPoint point);
    afx_msg void OnTimer(UINT_PTR nIDEvent);
    afx_msg int OnCreate(LPCREATESTRUCT lpCreateStruct);
    afx_msg void OnDestroy();
    DECLARE_MESSAGE_MAP()

private:
    float cameraX;
    float cameraY;
    uint64_t lastUpdateTime;
    uint64_t lastMoveTime;
    bool keys[256];
    int selectedTarget;
    int animFrame;

    void SendMove();
    void SendAttack();
    void RenderTile(CDC* pDC, int x, int y, TileType type);
    void RenderPlayer(CDC* pDC, const ClientPlayer& player, bool isLocal);
    void RenderMonster(CDC* pDC, const ClientMonster& monster);
    void RenderItem(CDC* pDC, const ClientItem& item);
    void RenderHUD(CDC* pDC, const CRect& rect);
    void RenderMinimap(CDC* pDC, const CRect& rect);
    void RenderChatBox(CDC* pDC, const CRect& rect);
    void RenderTargetInfo(CDC* pDC, const CRect& rect);
    void RenderSkillBar(CDC* pDC, const CRect& rect);
    int WorldToScreenX(float worldX, int screenWidth);
    int WorldToScreenY(float worldY, int screenHeight);
    float ScreenToWorldX(int screenX, int screenWidth);
    float ScreenToWorldY(int screenY, int screenHeight);
    bool IsVisible(float worldX, float worldY, int screenWidth, int screenHeight);
};

#ifndef _DEBUG
inline CGameView* CGameView::GetInstance() { return nullptr; }
#endif
