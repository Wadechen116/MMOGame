#include "pch.h"
#include "MMOGameApp.h"
#include "resource.h"

CMMOGameApp theApp;

BEGIN_MESSAGE_MAP(CMMOGameApp, CWinApp)
    ON_COMMAND(ID_APP_ABOUT, &CMMOGameApp::OnAppAbout)
END_MESSAGE_MAP()

    CMMOGameApp::CMMOGameApp()
    : m_pMainFrame(nullptr)
    , m_pLoginDialog(nullptr)
    , m_pChatDialog(nullptr)
    , m_pInventoryDialog(nullptr)
    , m_pGuildDialog(nullptr)
    , m_pLeaderboardDialog(nullptr)
    , m_pMainMenu(nullptr)
    , m_pGameView(nullptr)
{
}

BOOL CMMOGameApp::InitInstance()
{
    CWinApp::InitInstance();

    if (!NetworkClient::GetInstance().Initialize())
    {
        AfxMessageBox(_T("Failed to initialize network"));
        return FALSE;
    }

    m_pLoginDialog = new CLoginDialog();
    if (m_pLoginDialog->DoModal() != IDOK)
    {
        delete m_pLoginDialog;
        return FALSE;
    }

    delete m_pLoginDialog;
    m_pLoginDialog = nullptr;

    if (!GameState::GetInstance().isLoggedIn)
    {
        return FALSE;
    }

    CCharacterCreateDialog charCreate;
    if (charCreate.DoModal() != IDOK)
    {
        return FALSE;
    }

    m_pMainFrame = new CFrameWnd();
    m_pMainFrame->Create(nullptr, _T("MMO Online Game"), WS_OVERLAPPEDWINDOW,
        CRect(100, 100, 1000, 700));

    CreateMainMenu();
    m_pMainFrame->SetMenu(m_pMainMenu);

    SetupNetworkHandlers();

    CRect clientRect;
    m_pMainFrame->GetClientRect(&clientRect);

    m_pGameView = new CGameView();
    m_pGameView->Create(nullptr, nullptr, WS_CHILD | WS_VISIBLE, clientRect, m_pMainFrame, 1234);

    GameState::GetInstance().isInGame = true;

    m_pMainFrame->SetActiveView(m_pGameView);
    m_pMainFrame->ShowWindow(SW_SHOW);
    m_pMainFrame->UpdateWindow();

    m_pChatDialog = new CChatDialog(m_pMainFrame);
    m_pChatDialog->Create(IDD_CHAT_DIALOG, m_pMainFrame);
    m_pChatDialog->ShowWindow(SW_SHOW);

    m_pInventoryDialog = new CInventoryDialog(m_pMainFrame);
    m_pInventoryDialog->Create(IDD_INVENTORY_DIALOG, m_pMainFrame);
    m_pInventoryDialog->ShowWindow(SW_SHOW);

    m_pGuildDialog = new CGuildDialog(m_pMainFrame);
    m_pGuildDialog->Create(IDD_GUILD_DIALOG, m_pMainFrame);
    m_pGuildDialog->ShowWindow(SW_SHOW);

    m_pLeaderboardDialog = new CLeaderboardDialog(m_pMainFrame);
    m_pLeaderboardDialog->Create(IDD_LEADERBOARD_DIALOG, m_pMainFrame);
    m_pLeaderboardDialog->ShowWindow(SW_SHOW);

    return TRUE;
}

int CMMOGameApp::ExitInstance()
{
    NetworkClient::GetInstance().Disconnect();

    delete m_pChatDialog;
    delete m_pInventoryDialog;
    delete m_pGuildDialog;
    delete m_pLeaderboardDialog;
    delete m_pGameView;
    delete m_pMainMenu;
    delete m_pMainFrame;

    return CWinApp::ExitInstance();
}

void CMMOGameApp::OnAppAbout()
{
    AfxMessageBox(_T("MMO Online Game\nMFC C++ Client-Server Architecture"));
}

void CMMOGameApp::SetupNetworkHandlers()
{
    auto& state = GameState::GetInstance();

    NetworkClient::GetInstance().onReceive = [this](PacketType type, const char* data, size_t size) {
        auto& state = GameState::GetInstance();

        switch (type)
        {
        case PacketType::S2C_CharacterCreated:
        {
            if (size != sizeof(S2C_CharacterCreated)) break;
            state.characterCreated = true;
            state.socialReady = false; state.socialWorld = state.socialCharacter = 0;
            const C2S_SocialCapabilities capability{1};
            const PacketHeader header{PacketType::C2S_SocialCapabilities,sizeof capability};
            char bytes[sizeof header+sizeof capability];
            memcpy(bytes,&header,sizeof header); memcpy(bytes+sizeof header,&capability,sizeof capability);
            NetworkClient::GetInstance().Send(bytes,sizeof bytes);
            break;
        }

        case PacketType::S2C_SocialReady:
        {
            if (size != sizeof(S2C_SocialReady)) break;
            S2C_SocialReady ready{}; memcpy(&ready,data,sizeof ready);
            if (!SocialPlayerRules::Valid(ready)) break;
            state.socialReady = ready.version == 1;
            state.socialWorld = ready.world; state.socialCharacter = ready.character;
            break;
        }

        case PacketType::S2C_SocialDelivery:
        {
            if (size != sizeof(S2C_SocialDelivery) || !state.socialReady) break;
            S2C_SocialDelivery delivery{}; memcpy(&delivery,data,sizeof delivery);
            if (delivery.world != state.socialWorld || delivery.recipientCharacter != state.socialCharacter) break;
            const auto observation = state.socialInbox.Inspect(delivery);
            if (observation == SocialInbox::Observation::Invalid || observation == SocialInbox::Observation::Conflict) break;
            if (observation == SocialInbox::Observation::New)
            {
                const int count = MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,delivery.text,delivery.textLength,nullptr,0);
                if (count <= 0) break;
                CString message;
                auto* text = message.GetBuffer(count);
                const int converted = MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,delivery.text,delivery.textLength,text,count);
                message.ReleaseBuffer(converted > 0 ? converted : 0);
                if (converted != count) break;
                state.AddChatMessage(delivery.scope == 1 ? ChatChannel::Whisper : ChatChannel::Guild,
                    0,CString(delivery.senderName),message);
            }
            if (!state.socialInbox.RememberDisplayed(delivery)) break;
            const C2S_SocialReceipt receipt{delivery.world,delivery.recipientCharacter,delivery.serverHi,delivery.serverLo,delivery.recipientSeq};
            const PacketHeader header{PacketType::C2S_SocialReceipt,sizeof receipt};
            char bytes[sizeof header+sizeof receipt];
            memcpy(bytes,&header,sizeof header); memcpy(bytes+sizeof header,&receipt,sizeof receipt);
            NetworkClient::GetInstance().Send(bytes,sizeof bytes);
            break;
        }

        case PacketType::S2C_MapData:
        {
            if (size == sizeof(S2C_MapData))
            {
                S2C_MapData* mapData = (S2C_MapData*)data;
                state.mapWidth = mapData->width;
                state.mapHeight = mapData->height;
            }
            else
            {
                size_t tileCount = size;
                if (tileCount == state.mapWidth * state.mapHeight)
                {
                    state.mapTiles.assign((uint8_t*)data, (uint8_t*)data + tileCount);
                }
            }
            break;
        }

        case PacketType::S2C_PlayerEnter:
        {
            if (size != sizeof(S2C_PlayerEnter)) break;
            S2C_PlayerEnter* enter = (S2C_PlayerEnter*)data;
            if (enter->playerId == state.sessionId)
            {
                auto& local = state.localPlayer;
                local.id = enter->playerId;
                strncpy_s(local.name, enter->name, sizeof(local.name) - 1);
                local.characterClass = (CharacterClass)enter->characterClass;
                local.level = enter->level;
                local.x = enter->x;
                local.y = enter->y;
                local.guildId = enter->guildId;
                strncpy_s(local.guildName, enter->guildName, sizeof(local.guildName) - 1);
                break;
            }
            ClientPlayer player;
            player.id = enter->playerId;
            strncpy_s(player.name, enter->name, sizeof(player.name) - 1);
            player.characterClass = (CharacterClass)enter->characterClass;
            player.level = enter->level;
            player.x = enter->x;
            player.y = enter->y;
            player.guildId = enter->guildId;
            strncpy_s(player.guildName, enter->guildName, sizeof(player.guildName) - 1);
            state.remotePlayers[player.id] = player;

            CString msg;
            msg.Format(_T("%s has entered the game"), CString(player.name));
            state.AddChatMessage(ChatChannel::System, 0, _T("System"), msg);
            break;
        }

        case PacketType::S2C_PlayerLeave:
        {
            S2C_PlayerLeave* leave = (S2C_PlayerLeave*)data;
            auto it = state.remotePlayers.find(leave->playerId);
            if (it != state.remotePlayers.end())
            {
                CString msg;
                msg.Format(_T("%s has left the game"), CString(it->second.name));
                state.AddChatMessage(ChatChannel::System, 0, _T("System"), msg);
                state.remotePlayers.erase(it);
            }
            break;
        }

        case PacketType::S2C_PlayerMove:
        {
            S2C_PlayerMove* move = (S2C_PlayerMove*)data;
            if (move->playerId == state.sessionId)
            {
                state.localPlayer.x = move->x;
                state.localPlayer.y = move->y;
                break;
            }
            auto it = state.remotePlayers.find(move->playerId);
            if (it != state.remotePlayers.end())
            {
                it->second.x = move->x;
                it->second.y = move->y;
            }
            break;
        }

        case PacketType::S2C_PlayerUpdate:
        {
            S2C_PlayerUpdate* update = (S2C_PlayerUpdate*)data;
            if (update->playerId == state.sessionId)
            {
                state.localPlayer.level = update->level;
                state.localPlayer.hp = update->hp;
                state.localPlayer.maxHp = update->maxHp;
                state.localPlayer.mp = update->mp;
                state.localPlayer.maxMp = update->maxMp;
                state.localPlayer.attack = update->attack;
                state.localPlayer.defense = update->defense;
            }
            else
            {
                auto it = state.remotePlayers.find(update->playerId);
                if (it != state.remotePlayers.end())
                {
                    it->second.level = update->level;
                    it->second.hp = update->hp;
                    it->second.maxHp = update->maxHp;
                    it->second.mp = update->mp;
                    it->second.maxMp = update->maxMp;
                    it->second.attack = update->attack;
                    it->second.defense = update->defense;
                }
            }
            break;
        }

        case PacketType::S2C_MonsterSpawn:
        {
            S2C_MonsterSpawn* spawn = (S2C_MonsterSpawn*)data;
            ClientMonster monster;
            monster.id = spawn->monsterId;
            monster.type = (MonsterType)spawn->monsterType;
            monster.x = spawn->x;
            monster.y = spawn->y;
            monster.level = spawn->level;
            monster.hp = spawn->hp;
            monster.maxHp = spawn->maxHp;
            state.monsters[monster.id] = monster;
            break;
        }

        case PacketType::S2C_MonsterDie:
        {
            S2C_MonsterDie* die = (S2C_MonsterDie*)data;
            auto it = state.monsters.find(die->monsterId);
            if (it != state.monsters.end())
            {
                state.monsters.erase(it);
            }

            if (die->killerId == state.sessionId)
            {
                CString msg;
                msg.Format(_T("Defeated monster! EXP: %d, Gold: %d"), die->expReward, die->goldReward);
                state.AddChatMessage(ChatChannel::System, 0, _T("System"), msg);
            }
            break;
        }

        case PacketType::S2C_DamageResult:
        {
            S2C_DamageResult* dmg = (S2C_DamageResult*)data;
            auto monsterIt = state.monsters.find(dmg->targetId);
            if (monsterIt != state.monsters.end())
            {
                monsterIt->second.hp -= dmg->damage;
                monsterIt->second.lastHitTime = GetTickCount64();
            }
            break;
        }

        case PacketType::S2C_LevelUp:
        {
            S2C_LevelUp* levelUp = (S2C_LevelUp*)data;
            if (levelUp->playerId == state.sessionId)
            {
                state.localPlayer.level = levelUp->newLevel;
                state.localPlayer.maxHp = levelUp->newMaxHp;
                state.localPlayer.maxMp = levelUp->newMaxMp;
                state.localPlayer.attack = levelUp->newAttack;
                state.localPlayer.defense = levelUp->newDefense;
                state.localPlayer.hp = levelUp->newMaxHp;
                state.localPlayer.mp = levelUp->newMaxMp;

                CString msg;
                msg.Format(_T("LEVEL UP! You are now level %d!"), levelUp->newLevel);
                state.AddChatMessage(ChatChannel::System, 0, _T("System"), msg);
            }
            break;
        }

        case PacketType::S2C_ExpUpdate:
        {
            S2C_ExpUpdate* exp = (S2C_ExpUpdate*)data;
            state.localPlayer.exp = exp->currentExp;
            state.localPlayer.requiredExp = exp->requiredExp;
            state.localPlayer.level = exp->level;
            break;
        }

        case PacketType::S2C_ItemDrop:
        {
            S2C_ItemDrop* drop = (S2C_ItemDrop*)data;
            ClientItem item;
            item.entityId = drop->itemEntityId;
            item.itemId = drop->itemId;
            strncpy_s(item.name, drop->itemName, sizeof(item.name) - 1);
            item.rarity = drop->rarity;
            item.x = drop->x;
            item.y = drop->y;
            state.droppedItems[item.entityId] = item;
            break;
        }

        case PacketType::S2C_ItemPickup:
        {
            S2C_ItemPickup* pickup = (S2C_ItemPickup*)data;
            state.droppedItems.erase(pickup->itemEntityId);
            break;
        }

        case PacketType::S2C_ItemLeave:
        {
            if (size != sizeof(S2C_ItemLeave)) break;
            S2C_ItemLeave leave{};
            memcpy(&leave, data, sizeof leave);
            if (leave.itemEntityId) state.droppedItems.erase(leave.itemEntityId);
            break;
        }

        case PacketType::S2C_InventoryUpdate:
        {
            S2C_InventoryUpdate* inv = (S2C_InventoryUpdate*)data;
            if (inv->slotIndex < state.inventory.size())
            {
                auto& item = state.inventory[inv->slotIndex];
                item.itemId = inv->itemId;
                strncpy_s(item.name, inv->itemName, sizeof(item.name) - 1);
                item.rarity = inv->rarity;
                item.type = inv->itemType;
                item.quantity = inv->quantity;
            }
            break;
        }

        case PacketType::S2C_EquipUpdate:
        {
            S2C_EquipUpdate* equip = (S2C_EquipUpdate*)data;
            if (equip->playerId == state.sessionId && equip->slotIndex >= 0 &&
                static_cast<size_t>(equip->slotIndex) < state.equipment.size())
            {
                auto& eq = state.equipment[equip->slotIndex];
                eq.itemId = equip->itemId;
                strncpy_s(eq.name, equip->itemName, sizeof(eq.name) - 1);
            }
            break;
        }

        case PacketType::S2C_ChatMessage:
        {
            S2C_ChatMessage* chat = (S2C_ChatMessage*)data;
            state.AddChatMessage((ChatChannel)chat->channel, chat->senderId,
                CString(chat->senderName), CString(chat->message));
            break;
        }

        case PacketType::S2C_GuildChat:
        {
            S2C_GuildChat* chat = (S2C_GuildChat*)data;
            state.AddChatMessage(ChatChannel::Guild, chat->senderId,
                CString(chat->senderName), CString(chat->message));
            break;
        }

        case PacketType::S2C_GuildInfo:
        {
            if (size != sizeof(S2C_GuildInfo)) break;
            S2C_GuildInfo snapshot{};
            memcpy(&snapshot, data, sizeof(snapshot));
            snapshot.guildName[sizeof(snapshot.guildName) - 1] = '\0';
            snapshot.masterName[sizeof(snapshot.masterName) - 1] = '\0';
            const auto* info = &snapshot;
            if (info->guildId != state.guild.id || info->guildId == 0)
                state.guild = GuildInfo();
            state.guild.id = info->guildId;
            strncpy_s(state.guild.name, info->guildName, sizeof(state.guild.name) - 1);
            state.guild.masterId = info->masterId;
            strncpy_s(state.guild.masterName, info->masterName, sizeof(state.guild.masterName) - 1);
            state.guild.memberCount = info->memberCount;
            state.guild.maxMembers = info->maxMembers;
            state.guild.level = info->level;
            state.guild.exp = info->exp;
            state.localPlayer.guildId = info->guildId;
            strncpy_s(state.localPlayer.guildName, info->guildName, sizeof(state.localPlayer.guildName) - 1);
            if (m_pGuildDialog && ::IsWindow(m_pGuildDialog->GetSafeHwnd()))
                m_pGuildDialog->RefreshGuildInfo();
            break;
        }

        case PacketType::S2C_GuildMemberUpdate:
        {
            if (size != sizeof(S2C_GuildMemberUpdate)) break;
            S2C_GuildMemberUpdate snapshot{};
            memcpy(&snapshot, data, sizeof(snapshot));
            snapshot.memberName[sizeof(snapshot.memberName) - 1] = '\0';
            const auto* update = &snapshot;
            if (update->guildId != state.guild.id || update->action > 1) break;
            auto& members = state.guild.members;
            const auto existing = std::find_if(members.begin(), members.end(),
                [&](const GuildMemberInfo& member) { return member.playerId == update->memberId; });
            if (update->action == 0)
            {
                if (update->rank > (uint8_t)GuildRank::Master) break;
                GuildMemberInfo member;
                member.playerId = update->memberId;
                strncpy_s(member.name, update->memberName, sizeof(member.name) - 1);
                member.rank = (GuildRank)update->rank;
                member.level = 1;
                member.isOnline = true;
                if (existing == members.end()) members.push_back(member);
                else *existing = member;
            }
            else if (update->memberId == state.sessionId)
            {
                state.guild = GuildInfo();
                state.localPlayer.guildId = 0;
                state.localPlayer.guildName[0] = '\0';
            }
            else if (existing != members.end()) members.erase(existing);
            if (m_pGuildDialog && ::IsWindow(m_pGuildDialog->GetSafeHwnd()))
                m_pGuildDialog->RefreshGuildInfo();
            break;
        }

        case PacketType::S2C_LeaderboardData:
        {
            if (size == sizeof(S2C_LeaderboardData))
            {
                S2C_LeaderboardData* header = (S2C_LeaderboardData*)data;
                state.leaderboard.clear();
                state.leaderboard.reserve(header->entryCount);
            }
            else if (size == sizeof(LeaderboardEntry))
            {
                LeaderboardEntry* entry = (LeaderboardEntry*)data;
                state.leaderboard.push_back(*entry);
            }
            break;
        }

        case PacketType::S2C_Error:
        {
            S2C_Error* err = (S2C_Error*)data;
            state.AddChatMessage(ChatChannel::System, 0, _T("System"), CString(err->message));
            break;
        }

        case PacketType::S2C_HeartbeatAck:
            break;
        }
    };

    NetworkClient::GetInstance().onDisconnect = []() {
        GameState::GetInstance().isLoggedIn = false;
        GameState::GetInstance().isInGame = false;
        GameState::GetInstance().socialReady = false;
        GameState::GetInstance().socialWorld = GameState::GetInstance().socialCharacter = 0;
        AfxMessageBox(_T("Disconnected from server"));
    };
}

void CMMOGameApp::CreateMainMenu()
{
    m_pMainMenu = new CMenu();
    m_pMainMenu->CreateMenu();

    CMenu* pGameMenu = new CMenu();
    pGameMenu->CreatePopupMenu();
    pGameMenu->AppendMenu(MF_STRING, ID_GAME_CHAT, _T("&Chat"));
    pGameMenu->AppendMenu(MF_STRING, ID_GAME_INVENTORY, _T("&Inventory"));
    pGameMenu->AppendMenu(MF_STRING, ID_GAME_GUILD, _T("&Guild"));
    pGameMenu->AppendMenu(MF_STRING, ID_GAME_LEADERBOARD, _T("&Leaderboard"));
    pGameMenu->AppendMenu(MF_SEPARATOR);
    pGameMenu->AppendMenu(MF_STRING, ID_GAME_LOGOUT, _T("&Logout"));
    m_pMainMenu->AppendMenu(MF_POPUP, (UINT_PTR)pGameMenu->m_hMenu, _T("&Game"));

    CMenu* pHelpMenu = new CMenu();
    pHelpMenu->CreatePopupMenu();
    pHelpMenu->AppendMenu(MF_STRING, ID_HELP_CONTROLS, _T("&Controls"));
    pHelpMenu->AppendMenu(MF_STRING, ID_APP_ABOUT, _T("&About"));
    m_pMainMenu->AppendMenu(MF_POPUP, (UINT_PTR)pHelpMenu->m_hMenu, _T("&Help"));

    m_pMainFrame->SetMenu(m_pMainMenu);
}

void CMMOGameApp::ShowGameWindows()
{
    if (m_pChatDialog) m_pChatDialog->ShowWindow(SW_SHOW);
    if (m_pInventoryDialog) m_pInventoryDialog->ShowWindow(SW_SHOW);
    if (m_pGuildDialog) m_pGuildDialog->ShowWindow(SW_SHOW);
    if (m_pLeaderboardDialog) m_pLeaderboardDialog->ShowWindow(SW_SHOW);
}
