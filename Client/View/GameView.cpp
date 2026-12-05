#include "pch.h"
#include "GameView.h"
#include <cmath>
#include <algorithm>

IMPLEMENT_DYNCREATE(CGameView, CView)

static CGameView* s_instance = nullptr;

CGameView::CGameView()
    : cameraX(50), cameraY(50), lastUpdateTime(0), lastMoveTime(0)
    , selectedTarget(0), animFrame(0)
{
    ZeroMemory(keys, sizeof(keys));
    s_instance = this;
}

CGameView* CGameView::GetInstance()
{
    return s_instance;
}

BEGIN_MESSAGE_MAP(CGameView, CView)
    ON_WM_KEYDOWN()
    ON_WM_LBUTTONDOWN()
    ON_WM_RBUTTONDOWN()
    ON_WM_TIMER()
    ON_WM_CREATE()
    ON_WM_DESTROY()
END_MESSAGE_MAP()

BOOL CGameView::PreCreateWindow(CREATESTRUCT& cs)
{
    return CView::PreCreateWindow(cs);
}

void CGameView::OnDraw(CDC* pDC)
{
    CRect rect;
    GetClientRect(&rect);
    RenderGame(pDC, rect);
}

int CGameView::OnCreate(LPCREATESTRUCT lpCreateStruct)
{
    if (CView::OnCreate(lpCreateStruct) == -1)
        return -1;

    SetTimer(1, 33, nullptr);
    return 0;
}

void CGameView::OnDestroy()
{
    KillTimer(1);
    CView::OnDestroy();
}

void CGameView::OnTimer(UINT_PTR nIDEvent)
{
    if (nIDEvent == 1)
    {
        Update();
        Invalidate(FALSE);
    }
    CView::OnTimer(nIDEvent);
}

void CGameView::OnKeyDown(UINT nChar, UINT nRepCnt, UINT nFlags)
{
    HandleInput(nChar, nRepCnt, nFlags);
    CView::OnKeyDown(nChar, nRepCnt, nFlags);
}

void CGameView::OnLButtonDown(UINT nFlags, CPoint point)
{
    CRect rect;
    GetClientRect(&rect);
    HandleMouse(nFlags, point.x, point.y);
    CView::OnLButtonDown(nFlags, point);
}

void CGameView::OnRButtonDown(UINT nFlags, CPoint point)
{
    CRect rect;
    GetClientRect(&rect);

    float targetX = ScreenToWorldX(point.x, rect.Width());
    float targetY = ScreenToWorldY(point.y, rect.Height());

    for (auto& pair : GameState::GetInstance().monsters)
    {
        float dx = pair.second.x - targetX;
        float dy = pair.second.y - targetY;
        if (dx * dx + dy * dy < 1.0f)
        {
            selectedTarget = pair.first;
            break;
        }
    }

    CView::OnRButtonDown(nFlags, point);
}

void CGameView::Update()
{
    NetworkClient::GetInstance().Update();

    auto& state = GameState::GetInstance();
    if (!state.isInGame) return;

    uint64_t now = GetTickCount64();

    if (now - lastUpdateTime > HEARTBEAT_INTERVAL_MS)
    {
        uint8_t heartbeat = 1;
        PacketHeader header;
        header.type = PacketType::C2S_Heartbeat;
        header.size = sizeof(uint8_t);
        std::vector<char> buffer(sizeof(PacketHeader) + sizeof(uint8_t));
        memcpy(buffer.data(), &header, sizeof(PacketHeader));
        memcpy(buffer.data() + sizeof(PacketHeader), &heartbeat, sizeof(uint8_t));
        NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
        lastUpdateTime = now;
    }

    if (now - lastMoveTime > 50)
    {
        bool moved = false;
        float dx = 0, dy = 0;
        float speed = 0.15f;

        if (keys['W'] || keys[VK_UP]) { dy -= speed; moved = true; }
        if (keys['S'] || keys[VK_DOWN]) { dy += speed; moved = true; }
        if (keys['A'] || keys[VK_LEFT]) { dx -= speed; moved = true; }
        if (keys['D'] || keys[VK_RIGHT]) { dx += speed; moved = true; }

        if (moved)
        {
            state.localPlayer.x += dx;
            state.localPlayer.y += dy;
            state.localPlayer.x = std::max(0.5f, std::min((float)MAP_WIDTH - 0.5f, state.localPlayer.x));
            state.localPlayer.y = std::max(0.5f, std::min((float)MAP_HEIGHT - 0.5f, state.localPlayer.y));

            SendMove();
            lastMoveTime = now;
        }

        if (keys[VK_SPACE] && selectedTarget > 0)
        {
            SendAttack();
            keys[VK_SPACE] = false;
        }

        if (keys['1']) { keys['1'] = false; }
        if (keys['2']) { keys['2'] = false; }
        if (keys['3']) { keys['3'] = false; }
        if (keys['4']) { keys['4'] = false; }
    }

    cameraX += (state.localPlayer.x - cameraX) * 0.1f;
    cameraY += (state.localPlayer.y - cameraY) * 0.1f;

    animFrame = (animFrame + 1) % 4;
}

void CGameView::HandleInput(UINT nChar, UINT nRepCnt, UINT nFlags)
{
    if (nChar < 256)
        keys[nChar] = true;
}

void CGameView::HandleMouse(UINT nFlags, int x, int y)
{
    CRect rect;
    GetClientRect(&rect);

    float targetX = ScreenToWorldX(x, rect.Width());
    float targetY = ScreenToWorldY(y, rect.Height());

    auto& state = GameState::GetInstance();

    for (auto& pair : state.monsters)
    {
        float dx = pair.second.x - targetX;
        float dy = pair.second.y - targetY;
        if (dx * dx + dy * dy < 1.0f)
        {
            selectedTarget = pair.first;
            break;
        }
    }

    for (auto& pair : state.remotePlayers)
    {
        float dx = pair.second.x - targetX;
        float dy = pair.second.y - targetY;
        if (dx * dx + dy * dy < 1.0f)
        {
            selectedTarget = pair.first;
            break;
        }
    }
}

void CGameView::SendMove()
{
    auto& state = GameState::GetInstance();

    C2S_Move move;
    move.x = state.localPlayer.x;
    move.y = state.localPlayer.y;
    move.direction = 0;

    PacketHeader header;
    header.type = PacketType::C2S_Move;
    header.size = sizeof(C2S_Move);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_Move));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &move, sizeof(C2S_Move));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
}

void CGameView::SendAttack()
{
    if (selectedTarget == 0) return;

    C2S_Attack attack;
    attack.targetId = selectedTarget;

    PacketHeader header;
    header.type = PacketType::C2S_Attack;
    header.size = sizeof(C2S_Attack);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_Attack));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &attack, sizeof(C2S_Attack));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
}

void CGameView::RenderGame(CDC* pDC, const CRect& rect)
{
    auto& state = GameState::GetInstance();
    if (!state.isInGame) return;

    CDC memDC;
    memDC.CreateCompatibleDC(pDC);
    CBitmap bitmap;
    bitmap.CreateCompatibleBitmap(pDC, rect.Width(), rect.Height());
    CBitmap* pOldBitmap = memDC.SelectObject(&bitmap);

    memDC.FillSolidRect(&rect, RGB(20, 20, 30));

    for (int y = 0; y < VIEWPORT_HEIGHT + 2; y++)
    {
        for (int x = 0; x < VIEWPORT_WIDTH + 2; x++)
        {
            int worldX = (int)cameraX - VIEWPORT_WIDTH / 2 + x;
            int worldY = (int)cameraY - VIEWPORT_HEIGHT / 2 + y;

            if (worldX >= 0 && worldX < (int)state.mapWidth && worldY >= 0 && worldY < (int)state.mapHeight)
            {
                TileType tile = (TileType)state.mapTiles[worldY * state.mapWidth + worldX];
                RenderTile(&memDC, x, y, tile);
            }
        }
    }

    for (auto& pair : state.droppedItems)
    {
        if (IsVisible(pair.second.x, pair.second.y, rect.Width(), rect.Height()))
        {
            RenderItem(&memDC, pair.second);
        }
    }

    for (auto& pair : state.monsters)
    {
        if (IsVisible(pair.second.x, pair.second.y, rect.Width(), rect.Height()))
        {
            RenderMonster(&memDC, pair.second);
        }
    }

    for (auto& pair : state.remotePlayers)
    {
        if (IsVisible(pair.second.x, pair.second.y, rect.Width(), rect.Height()))
        {
            RenderPlayer(&memDC, pair.second, false);
        }
    }

    RenderPlayer(&memDC, state.localPlayer, true);

    RenderHUD(&memDC, rect);
    RenderMinimap(&memDC, rect);
    RenderChatBox(&memDC, rect);
    RenderSkillBar(&memDC, rect);

    if (selectedTarget > 0)
    {
        RenderTargetInfo(&memDC, rect);
    }

    pDC->BitBlt(0, 0, rect.Width(), rect.Height(), &memDC, 0, 0, SRCCOPY);
    memDC.SelectObject(pOldBitmap);
}

void CGameView::RenderTile(CDC* pDC, int x, int y, TileType type)
{
    int tileSize = TILE_SIZE;
    CRect rect(x * tileSize, y * tileSize, (x + 1) * tileSize, (y + 1) * tileSize);

    switch (type)
    {
    case TileType::Grass:
        pDC->FillSolidRect(&rect, RGB(34, 120, 34));
        break;
    case TileType::Water:
        pDC->FillSolidRect(&rect, RGB(30, 60, 150));
        break;
    case TileType::Tree:
        pDC->FillSolidRect(&rect, RGB(34, 120, 34));
        pDC->FillSolidRect(CRect(x * tileSize + 8, y * tileSize + 4, (x + 1) * tileSize - 8, y * tileSize + 16), RGB(20, 80, 20));
        pDC->FillSolidRect(CRect(x * tileSize + 12, y * tileSize + 16, x * tileSize + 20, (y + 1) * tileSize), RGB(100, 60, 20));
        break;
    case TileType::Rock:
        pDC->FillSolidRect(&rect, RGB(34, 120, 34));
        pDC->FillSolidRect(CRect(x * tileSize + 6, y * tileSize + 10, (x + 1) * tileSize - 6, (y + 1) * tileSize - 6), RGB(120, 120, 120));
        break;
    case TileType::Path:
        pDC->FillSolidRect(&rect, RGB(160, 140, 100));
        break;
    case TileType::Wall:
        pDC->FillSolidRect(&rect, RGB(80, 80, 80));
        break;
    default:
        pDC->FillSolidRect(&rect, RGB(34, 120, 34));
        break;
    }
}

void CGameView::RenderPlayer(CDC* pDC, const ClientPlayer& player, bool isLocal)
{
    int sx = WorldToScreenX(player.x, 800);
    int sy = WorldToScreenY(player.y, 600);
    int size = TILE_SIZE;

    COLORREF bodyColor;
    switch (player.characterClass)
    {
    case CharacterClass::Warrior: bodyColor = RGB(180, 80, 80); break;
    case CharacterClass::Mage: bodyColor = RGB(80, 80, 200); break;
    case CharacterClass::Archer: bodyColor = RGB(80, 180, 80); break;
    case CharacterClass::Assassin: bodyColor = RGB(120, 80, 160); break;
    default: bodyColor = RGB(200, 200, 200); break;
    }

    if (isLocal)
    {
        pDC->FillSolidRect(CRect(sx - size/2 + 2, sy - size/2 + 2, sx + size/2 + 2, sy + size/2 + 2), RGB(0, 0, 0));
    }

    pDC->FillSolidRect(CRect(sx - size/2, sy - size/2, sx + size/2, sy + size/2), bodyColor);

    pDC->FillSolidRect(CRect(sx - 4, sy - size/2 - 4, sx + 4, sy - size/2 + 4), RGB(255, 220, 180));

    int barWidth = size;
    int barHeight = 4;
    int barY = sy + size/2 + 2;

    pDC->FillSolidRect(CRect(sx - barWidth/2, barY, sx + barWidth/2, barY + barHeight), RGB(60, 60, 60));
    int hpWidth = (int)(barWidth * (float)player.hp / player.maxHp);
    pDC->FillSolidRect(CRect(sx - barWidth/2, barY, sx - barWidth/2 + hpWidth, barY + barHeight), RGB(200, 50, 50));

    int mpY = barY + barHeight + 1;
    pDC->FillSolidRect(CRect(sx - barWidth/2, mpY, sx + barWidth/2, mpY + barHeight), RGB(60, 60, 60));
    int mpWidth = (int)(barWidth * (float)player.mp / player.maxMp);
    pDC->FillSolidRect(CRect(sx - barWidth/2, mpY, sx - barWidth/2 + mpWidth, mpY + barHeight), RGB(50, 50, 200));

    CString name(player.name);
    pDC->SetTextColor(RGB(255, 255, 255));
    pDC->SetBkMode(TRANSPARENT);
    pDC->TextOutW(sx - 20, sy - size/2 - 18, name);

    CString levelStr;
    levelStr.Format(_T("Lv.%d"), player.level);
    pDC->SetTextColor(RGB(255, 255, 100));
    pDC->TextOutW(sx - 15, sy + size/2 + 10, levelStr);

    if (player.guildId > 0)
    {
        CString guildName(player.guildName);
        if (guildName.GetLength() > 0)
        {
            pDC->SetTextColor(RGB(100, 200, 255));
            pDC->TextOutW(sx - 20, sy + size/2 + 22, _T("[") + guildName + _T("]"));
        }
    }
}

void CGameView::RenderMonster(CDC* pDC, const ClientMonster& monster)
{
    int sx = WorldToScreenX(monster.x, 800);
    int sy = WorldToScreenY(monster.y, 600);
    int size = TILE_SIZE;

    COLORREF color;
    switch (monster.type)
    {
    case MonsterType::Slime: color = RGB(50, 200, 50); break;
    case MonsterType::Goblin: color = RGB(100, 180, 50); break;
    case MonsterType::Skeleton: color = RGB(220, 220, 200); break;
    case MonsterType::Orc: color = RGB(80, 120, 50); break;
    case MonsterType::Demon: color = RGB(200, 50, 50); break;
    case MonsterType::Dragon: color = RGB(200, 100, 50); break;
    case MonsterType::Boss: color = RGB(150, 0, 200); break;
    default: color = RGB(150, 150, 150); break;
    }

    pDC->FillSolidRect(CRect(sx - size/2, sy - size/2, sx + size/2, sy + size/2), color);

    pDC->FillSolidRect(CRect(sx - 6, sy - 6, sx - 2, sy - 2), RGB(0, 0, 0));
    pDC->FillSolidRect(CRect(sx + 2, sy - 6, sx + 6, sy - 2), RGB(0, 0, 0));

    int barWidth = size + 10;
    int barHeight = 4;
    int barY = sy + size/2 + 2;

    pDC->FillSolidRect(CRect(sx - barWidth/2, barY, sx + barWidth/2, barY + barHeight), RGB(60, 60, 60));
    int hpWidth = (int)(barWidth * (float)monster.hp / monster.maxHp);
    pDC->FillSolidRect(CRect(sx - barWidth/2, barY, sx - barWidth/2 + hpWidth, barY + barHeight), RGB(200, 50, 50));

    CString levelStr;
    levelStr.Format(_T("Lv.%d"), monster.level);
    pDC->SetTextColor(RGB(255, 100, 100));
    pDC->SetBkMode(TRANSPARENT);
    pDC->TextOutW(sx - 15, sy - size/2 - 14, levelStr);

    if (selectedTarget == monster.id)
    {
        pDC->SelectStockObject(NULL_BRUSH);
        CPen pen(PS_SOLID, 2, RGB(255, 255, 0));
        CPen* oldPen = pDC->SelectObject(&pen);
        pDC->Rectangle(CRect(sx - size/2 - 4, sy - size/2 - 4, sx + size/2 + 4, sy + size/2 + 4));
        pDC->SelectObject(oldPen);
    }
}

void CGameView::RenderItem(CDC* pDC, const ClientItem& item)
{
    int sx = WorldToScreenX(item.x, 800);
    int sy = WorldToScreenY(item.y, 600);
    int size = 16;

    COLORREF color;
    switch ((ItemRarity)item.rarity)
    {
    case ItemRarity::Common: color = RGB(200, 200, 200); break;
    case ItemRarity::Uncommon: color = RGB(50, 200, 50); break;
    case ItemRarity::Rare: color = RGB(50, 100, 255); break;
    case ItemRarity::Epic: color = RGB(180, 50, 255); break;
    case ItemRarity::Legendary: color = RGB(255, 150, 0); break;
    default: color = RGB(255, 255, 255); break;
    }

    pDC->FillSolidRect(CRect(sx - size/2, sy - size/2, sx + size/2, sy + size/2), color);
    pDC->SelectStockObject(NULL_BRUSH);
    CPen pen(PS_SOLID, 1, RGB(255, 255, 255));
    CPen* oldPen = pDC->SelectObject(&pen);
    pDC->Rectangle(CRect(sx - size/2, sy - size/2, sx + size/2, sy + size/2));
    pDC->SelectObject(oldPen);
}

void CGameView::RenderHUD(CDC* pDC, const CRect& rect)
{
    auto& state = GameState::GetInstance();
    auto& player = state.localPlayer;

    CRect hudRect(10, 10, 250, 80);
    pDC->FillSolidRect(&hudRect, RGB(0, 0, 0));
    pDC->SelectStockObject(NULL_BRUSH);
    CPen pen(PS_SOLID, 1, RGB(100, 100, 100));
    CPen* oldPen = pDC->SelectObject(&pen);
    pDC->Rectangle(&hudRect);
    pDC->SelectObject(oldPen);

    int barWidth = 200;
    int barHeight = 16;
    int x = 20;
    int y = 18;

    pDC->SetTextColor(RGB(255, 255, 255));
    pDC->SetBkMode(TRANSPARENT);
    CString nameAndLevel;
    nameAndLevel.Format(_T("%s (Lv.%d)"), CString(player.name), player.level);
    pDC->TextOutW(x, y, nameAndLevel);

    y += 18;
    pDC->FillSolidRect(CRect(x, y, x + barWidth, y + barHeight), RGB(60, 60, 60));
    int hpWidth = (int)(barWidth * (float)player.hp / player.maxHp);
    pDC->FillSolidRect(CRect(x, y, x + hpWidth, y + barHeight), RGB(200, 50, 50));
    CString hpStr;
    hpStr.Format(_T("HP: %d / %d"), player.hp, player.maxHp);
    pDC->SetTextColor(RGB(255, 255, 255));
    pDC->TextOutW(x + 5, y + 1, hpStr);

    y += barHeight + 2;
    pDC->FillSolidRect(CRect(x, y, x + barWidth, y + barHeight), RGB(60, 60, 60));
    int mpWidth = (int)(barWidth * (float)player.mp / player.maxMp);
    pDC->FillSolidRect(CRect(x, y, x + mpWidth, y + barHeight), RGB(50, 50, 200));
    CString mpStr;
    mpStr.Format(_T("MP: %d / %d"), player.mp, player.maxMp);
    pDC->TextOutW(x + 5, y + 1, mpStr);

    y += barHeight + 4;
    CString expStr;
    expStr.Format(_T("EXP: %d / %d  |  Gold: %d"), player.exp, player.requiredExp, player.gold);
    pDC->SetTextColor(RGB(255, 255, 100));
    pDC->TextOutW(x, y, expStr);

    CString statsStr;
    statsStr.Format(_T("ATK: %d  |  DEF: %d"), player.attack, player.defense);
    pDC->SetTextColor(RGB(200, 200, 200));
    pDC->TextOutW(x, y + 14, statsStr);
}

void CGameView::RenderMinimap(CDC* pDC, const CRect& rect)
{
    auto& state = GameState::GetInstance();
    int mapSize = 150;
    int x = rect.Width() - mapSize - 10;
    int y = 10;

    CRect minimapRect(x, y, x + mapSize, y + mapSize);
    pDC->FillSolidRect(&minimapRect, RGB(0, 0, 0));
    pDC->SelectStockObject(NULL_BRUSH);
    CPen pen(PS_SOLID, 1, RGB(100, 100, 100));
    CPen* oldPen = pDC->SelectObject(&pen);
    pDC->Rectangle(&minimapRect);
    pDC->SelectObject(oldPen);

    float scale = (float)mapSize / MAP_WIDTH;

    for (int my = 0; my < MAP_HEIGHT; my++)
    {
        for (int mx = 0; mx < MAP_WIDTH; mx++)
        {
            TileType tile = (TileType)state.mapTiles[my * MAP_WIDTH + mx];
            COLORREF color;
            switch (tile)
            {
            case TileType::Grass: color = RGB(0, 80, 0); break;
            case TileType::Water: color = RGB(0, 0, 100); break;
            case TileType::Tree: color = RGB(0, 60, 0); break;
            case TileType::Rock: color = RGB(80, 80, 80); break;
            case TileType::Path: color = RGB(100, 90, 60); break;
            case TileType::Wall: color = RGB(50, 50, 50); break;
            default: color = RGB(0, 80, 0); break;
            }
            pDC->SetPixelV(x + (int)(mx * scale), y + (int)(my * scale), color);
        }
    }

    for (auto& pair : state.monsters)
    {
        int mx = x + (int)(pair.second.x * scale);
        int my = y + (int)(pair.second.y * scale);
        pDC->SetPixelV(mx, my, RGB(255, 0, 0));
    }

    for (auto& pair : state.remotePlayers)
    {
        int mx = x + (int)(pair.second.x * scale);
        int my = y + (int)(pair.second.y * scale);
        pDC->SetPixelV(mx, my, RGB(0, 200, 255));
    }

    int px = x + (int)(state.localPlayer.x * scale);
    int py = y + (int)(state.localPlayer.y * scale);
    pDC->FillSolidRect(CRect(px - 2, py - 2, px + 2, py + 2), RGB(255, 255, 0));
}

void CGameView::RenderChatBox(CDC* pDC, const CRect& rect)
{
    auto& state = GameState::GetInstance();
    int chatWidth = 350;
    int chatHeight = 120;
    int x = 10;
    int y = rect.Height() - chatHeight - 10;

    CRect chatRect(x, y, x + chatWidth, y + chatHeight);
    pDC->FillSolidRect(&chatRect, RGB(0, 0, 0));
    pDC->SelectStockObject(NULL_BRUSH);
    CPen pen(PS_SOLID, 1, RGB(80, 80, 80));
    CPen* oldPen = pDC->SelectObject(&pen);
    pDC->Rectangle(&chatRect);
    pDC->SelectObject(oldPen);

    pDC->SetBkMode(TRANSPARENT);
    int lines = std::min((int)state.chatMessages.size(), 8);
    int startIdx = (int)state.chatMessages.size() - lines;

    for (int i = 0; i < lines; i++)
    {
        int idx = startIdx + i;
        if (idx < 0 || idx >= (int)state.chatMessages.size()) continue;

        auto& msg = state.chatMessages[idx];
        COLORREF color;
        switch (msg.channel)
        {
        case ChatChannel::Guild: color = RGB(0, 255, 0); break;
        case ChatChannel::System: color = RGB(255, 255, 0); break;
        case ChatChannel::Whisper: color = RGB(255, 0, 255); break;
        default: color = RGB(255, 255, 255); break;
        }

        pDC->SetTextColor(color);
        CString line;
        line.Format(_T("[%s]: %s"), CString(msg.senderName), CString(msg.message));
        pDC->TextOutW(x + 5, y + 5 + i * 14, line);
    }
}

void CGameView::RenderTargetInfo(CDC* pDC, const CRect& rect)
{
    auto& state = GameState::GetInstance();

    auto monsterIt = state.monsters.find(selectedTarget);
    if (monsterIt != state.monsters.end())
    {
        auto& monster = monsterIt->second;
        int x = rect.Width() / 2 - 100;
        int y = 10;
        int width = 200;
        int height = 50;

        CRect targetRect(x, y, x + width, y + height);
        pDC->FillSolidRect(&targetRect, RGB(40, 0, 0));
        pDC->SelectStockObject(NULL_BRUSH);
        CPen pen(PS_SOLID, 1, RGB(200, 50, 50));
        CPen* oldPen = pDC->SelectObject(&pen);
        pDC->Rectangle(&targetRect);
        pDC->SelectObject(oldPen);

        CString name;
        switch (monster.type)
        {
        case MonsterType::Slime: name = _T("Slime"); break;
        case MonsterType::Goblin: name = _T("Goblin"); break;
        case MonsterType::Skeleton: name = _T("Skeleton"); break;
        case MonsterType::Orc: name = _T("Orc"); break;
        case MonsterType::Demon: name = _T("Demon"); break;
        case MonsterType::Dragon: name = _T("Dragon"); break;
        case MonsterType::Boss: name = _T("Boss"); break;
        default: name = _T("Unknown"); break;
        }

        CString title;
        title.Format(_T("%s Lv.%d"), name, monster.level);
        pDC->SetTextColor(RGB(255, 100, 100));
        pDC->SetBkMode(TRANSPARENT);
        pDC->TextOutW(x + 5, y + 5, title);

        int barWidth = width - 20;
        int barHeight = 10;
        int barY = y + 22;
        pDC->FillSolidRect(CRect(x + 10, barY, x + 10 + barWidth, barY + barHeight), RGB(60, 60, 60));
        int hpWidth = (int)(barWidth * (float)monster.hp / monster.maxHp);
        pDC->FillSolidRect(CRect(x + 10, barY, x + 10 + hpWidth, barY + barHeight), RGB(200, 50, 50));

        CString hpStr;
        hpStr.Format(_T("%d / %d"), monster.hp, monster.maxHp);
        pDC->SetTextColor(RGB(255, 255, 255));
        pDC->TextOutW(x + 5, barY + barHeight + 5, hpStr);
    }
    else
    {
        auto playerIt = state.remotePlayers.find(selectedTarget);
        if (playerIt != state.remotePlayers.end())
        {
            auto& player = playerIt->second;
            int x = rect.Width() / 2 - 100;
            int y = 10;
            int width = 200;
            int height = 50;

            CRect targetRect(x, y, x + width, y + height);
            pDC->FillSolidRect(&targetRect, RGB(0, 0, 40));
            pDC->SelectStockObject(NULL_BRUSH);
            CPen pen(PS_SOLID, 1, RGB(50, 50, 200));
            CPen* oldPen = pDC->SelectObject(&pen);
            pDC->Rectangle(&targetRect);
            pDC->SelectObject(oldPen);

            CString title;
            title.Format(_T("%s Lv.%d"), CString(player.name), player.level);
            pDC->SetTextColor(RGB(100, 100, 255));
            pDC->SetBkMode(TRANSPARENT);
            pDC->TextOutW(x + 5, y + 5, title);

            int barWidth = width - 20;
            int barHeight = 10;
            int barY = y + 22;
            pDC->FillSolidRect(CRect(x + 10, barY, x + 10 + barWidth, barY + barHeight), RGB(60, 60, 60));
            int hpWidth = (int)(barWidth * (float)player.hp / player.maxHp);
            pDC->FillSolidRect(CRect(x + 10, barY, x + 10 + hpWidth, barY + barHeight), RGB(200, 50, 50));
        }
        else
        {
            selectedTarget = 0;
        }
    }
}

void CGameView::RenderSkillBar(CDC* pDC, const CRect& rect)
{
    auto& state = GameState::GetInstance();
    int slotSize = 40;
    int spacing = 5;
    int totalWidth = 4 * (slotSize + spacing);
    int x = rect.Width() / 2 - totalWidth / 2;
    int y = rect.Height() - slotSize - 15;

    for (int i = 0; i < 4; i++)
    {
        CRect slotRect(x + i * (slotSize + spacing), y, x + i * (slotSize + spacing) + slotSize, y + slotSize);
        pDC->FillSolidRect(&slotRect, RGB(40, 40, 40));
        pDC->SelectStockObject(NULL_BRUSH);
        CPen pen(PS_SOLID, 1, RGB(150, 150, 150));
        CPen* oldPen = pDC->SelectObject(&pen);
        pDC->Rectangle(&slotRect);
        pDC->SelectObject(oldPen);

        CString key;
        key.Format(_T("%d"), i + 1);
        pDC->SetTextColor(RGB(255, 255, 255));
        pDC->SetBkMode(TRANSPARENT);
        pDC->TextOutW(slotRect.left + 2, slotRect.top + 2, key);

        if (i < 4)
        {
            CString skillName;
            skillName.Format(_T("S%d"), i + 1);
            pDC->TextOutW(slotRect.left + 5, slotRect.top + 15, skillName);
        }
    }
}

int CGameView::WorldToScreenX(float worldX, int screenWidth)
{
    return (int)((worldX - cameraX) * TILE_SIZE) + screenWidth / 2;
}

int CGameView::WorldToScreenY(float worldY, int screenHeight)
{
    return (int)((worldY - cameraY) * TILE_SIZE) + screenHeight / 2;
}

float CGameView::ScreenToWorldX(int screenX, int screenWidth)
{
    return cameraX + (screenX - screenWidth / 2) / (float)TILE_SIZE;
}

float CGameView::ScreenToWorldY(int screenY, int screenHeight)
{
    return cameraY + (screenY - screenHeight / 2) / (float)TILE_SIZE;
}

bool CGameView::IsVisible(float worldX, float worldY, int screenWidth, int screenHeight)
{
    float viewRangeX = VIEWPORT_WIDTH / 2.0f + 2;
    float viewRangeY = VIEWPORT_HEIGHT / 2.0f + 2;
    return fabs(worldX - cameraX) < viewRangeX && fabs(worldY - cameraY) < viewRangeY;
}
