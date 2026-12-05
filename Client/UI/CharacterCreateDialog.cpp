#include "pch.h"
#include "CharacterCreateDialog.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

IMPLEMENT_DYNAMIC(CCharacterCreateDialog, CDialogEx)

CCharacterCreateDialog::CCharacterCreateDialog(CWnd* pParent)
    : CDialogEx(IDD_CHARACTER_CREATE_DIALOG, pParent)
    , m_selectedClass(0)
{
}

CCharacterCreateDialog::~CCharacterCreateDialog()
{
}

void CCharacterCreateDialog::DoDataExchange(CDataExchange* pDX)
{
    CDialogEx::DoDataExchange(pDX);
    DDX_Text(pDX, IDC_EDIT_CHAR_NAME, m_charName);
    DDX_CBIndex(pDX, IDC_COMBO_CLASS, m_selectedClass);
    DDX_Control(pDX, IDC_COMBO_CLASS, m_classCombo);
    DDX_Control(pDX, IDC_EDIT_CHAR_NAME, m_nameEdit);
}

BEGIN_MESSAGE_MAP(CCharacterCreateDialog, CDialogEx)
    ON_BN_CLICKED(IDC_BTN_CREATE, &CCharacterCreateDialog::OnBnClickedCreate)
    ON_CBN_SELCHANGE(IDC_COMBO_CLASS, &CCharacterCreateDialog::OnCbnSelchangeClassCombo)
END_MESSAGE_MAP()

BOOL CCharacterCreateDialog::OnInitDialog()
{
    CDialogEx::OnInitDialog();

    m_classCombo.AddString(_T("Warrior - High HP and Defense"));
    m_classCombo.AddString(_T("Mage - Powerful Magic Skills"));
    m_classCombo.AddString(_T("Archer - Ranged Attacks"));
    m_classCombo.AddString(_T("Assassin - High Critical Damage"));
    m_classCombo.SetCurSel(0);

    return TRUE;
}

void CCharacterCreateDialog::OnBnClickedCreate()
{
    UpdateData(TRUE);

    if (m_charName.GetLength() == 0)
    {
        AfxMessageBox(_T("Please enter a character name"));
        return;
    }

    auto& state = GameState::GetInstance();
    state.characterCreated = false;
    state.isInGame = false;
    state.lastErrorMessage[0] = '\0';
    state.localPlayer = ClientPlayer();
    state.localPlayer.id = state.sessionId;
    state.localPlayer.characterClass = (CharacterClass)m_selectedClass;
    CT2A requestedName(m_charName);
    strncpy_s(state.localPlayer.name, requestedName.m_psz, sizeof(state.localPlayer.name) - 1);
    state.inventory.assign(MAX_INVENTORY_SLOTS, InventoryItem());
    state.equipment.assign(MAX_EQUIP_SLOTS, EquippedItem());
    state.remotePlayers.clear();
    state.monsters.clear();
    state.droppedItems.clear();
    state.guild = GuildInfo();
    GetDlgItem(IDC_BTN_CREATE)->EnableWindow(FALSE);

    // Update() may dispatch CREATED and the restore snapshot in one batch. Keep
    // this callback valid until the app installs its regular gameplay handler.
    const auto failed = std::make_shared<bool>(false);
    NetworkClient::GetInstance().onReceive = [&state, failed](PacketType type, const char* data, size_t size) {
        if (type == PacketType::S2C_CharacterCreated)
        {
            if (size != sizeof(S2C_CharacterCreated)) return;
            S2C_CharacterCreated created{};
            memcpy(&created, data, sizeof(created));
            if (created.playerId == 0 || created.playerId != state.sessionId) return;
            state.localPlayer.id = created.playerId;
            state.characterCreated = true;
        }
        else if (type == PacketType::S2C_PlayerMove)
        {
            if (size != sizeof(S2C_PlayerMove)) return;
            S2C_PlayerMove move{};
            memcpy(&move, data, sizeof(move));
            if (move.playerId != state.sessionId || !std::isfinite(move.x) || !std::isfinite(move.y)) return;
            state.localPlayer.x = move.x;
            state.localPlayer.y = move.y;
        }
        else if (type == PacketType::S2C_PlayerUpdate)
        {
            if (size != sizeof(S2C_PlayerUpdate)) return;
            S2C_PlayerUpdate update{};
            memcpy(&update, data, sizeof(update));
            if (update.playerId != state.sessionId || update.level < 1 || update.level > MAX_LEVEL ||
                update.hp < 0 || update.mp < 0 || update.maxHp <= 0 || update.maxMp < 0 ||
                update.hp > update.maxHp || update.mp > update.maxMp ||
                update.attack < 0 || update.defense < 0) return;
            state.localPlayer.level = update.level;
            state.localPlayer.hp = update.hp;
            state.localPlayer.maxHp = update.maxHp;
            state.localPlayer.mp = update.mp;
            state.localPlayer.maxMp = update.maxMp;
            state.localPlayer.attack = update.attack;
            state.localPlayer.defense = update.defense;
        }
        else if (type == PacketType::S2C_ExpUpdate)
        {
            // This packet has no player ID and is unicast to its owning session.
            if (size != sizeof(S2C_ExpUpdate)) return;
            S2C_ExpUpdate update{};
            memcpy(&update, data, sizeof(update));
            if (update.level < 1 || update.level > MAX_LEVEL) return;
            state.localPlayer.level = (uint16_t)update.level;
            state.localPlayer.exp = update.currentExp;
            state.localPlayer.requiredExp = update.requiredExp;
        }
        else if (type == PacketType::S2C_InventoryUpdate)
        {
            // Inventory updates likewise carry only a local inventory slot.
            if (size != sizeof(S2C_InventoryUpdate)) return;
            S2C_InventoryUpdate update{};
            memcpy(&update, data, sizeof(update));
            if (update.slotIndex >= state.inventory.size() ||
                update.rarity > (uint8_t)ItemRarity::Legendary ||
                update.itemType > (uint8_t)ItemType::Material ||
                ((update.itemId == 0) != (update.quantity == 0))) return;
            auto& item = state.inventory[update.slotIndex];
            item = InventoryItem();
            item.itemId = update.itemId;
            memcpy(item.name, update.itemName, sizeof(item.name));
            item.name[sizeof(item.name) - 1] = '\0';
            item.rarity = update.rarity;
            item.type = update.itemType;
            item.quantity = update.quantity;
        }
        else if (type == PacketType::S2C_EquipUpdate)
        {
            if (size != sizeof(S2C_EquipUpdate)) return;
            S2C_EquipUpdate update{};
            memcpy(&update, data, sizeof(update));
            if (update.playerId != state.sessionId || update.slotIndex >= state.equipment.size()) return;
            auto& item = state.equipment[update.slotIndex];
            item.itemId = update.itemId;
            memcpy(item.name, update.itemName, sizeof(item.name));
            item.name[sizeof(item.name) - 1] = '\0';
        }
        else if (type == PacketType::S2C_MapData)
        {
            if (size == sizeof(S2C_MapData))
            {
                S2C_MapData mapData{};
                memcpy(&mapData, data, sizeof(mapData));
                if (mapData.width == 0 || mapData.height == 0 ||
                    mapData.width > MAP_WIDTH || mapData.height > MAP_HEIGHT ||
                    mapData.tileCount != mapData.width * mapData.height) return;
                state.mapWidth = mapData.width;
                state.mapHeight = mapData.height;
            }
            else if (size > 0 && size == (size_t)state.mapWidth * state.mapHeight)
            {
                state.mapTiles.assign((const uint8_t*)data, (const uint8_t*)data + size);
            }
        }
        else if (type == PacketType::S2C_MonsterSpawn)
        {
            if (size != sizeof(S2C_MonsterSpawn)) return;
            S2C_MonsterSpawn spawn{};
            memcpy(&spawn, data, sizeof(spawn));
            if (!std::isfinite(spawn.x) || !std::isfinite(spawn.y) ||
                spawn.monsterType > (uint8_t)MonsterType::Boss) return;
            ClientMonster monster;
            monster.id = spawn.monsterId;
            monster.type = (MonsterType)spawn.monsterType;
            monster.x = spawn.x;
            monster.y = spawn.y;
            monster.level = spawn.level;
            monster.hp = spawn.hp;
            monster.maxHp = spawn.maxHp;
            state.monsters[monster.id] = monster;
        }
        else if (type == PacketType::S2C_PlayerEnter)
        {
            if (size != sizeof(S2C_PlayerEnter)) return;
            S2C_PlayerEnter enter{};
            memcpy(&enter, data, sizeof(enter));
            if (enter.characterClass > (uint8_t)CharacterClass::Assassin ||
                !std::isfinite(enter.x) || !std::isfinite(enter.y)) return;
            // A self snapshot supplies the saved class when legacy CREATE is
            // being used to select a character with a different dropdown class.
            ClientPlayer* player = enter.playerId == state.sessionId
                ? &state.localPlayer : &state.remotePlayers[enter.playerId];
            player->id = enter.playerId;
            memcpy(player->name, enter.name, sizeof(player->name));
            player->name[sizeof(player->name) - 1] = '\0';
            player->characterClass = (CharacterClass)enter.characterClass;
            player->level = enter.level;
            player->x = enter.x;
            player->y = enter.y;
            player->guildId = enter.guildId;
            memcpy(player->guildName, enter.guildName, sizeof(player->guildName));
            player->guildName[sizeof(player->guildName) - 1] = '\0';
        }
        else if (type == PacketType::S2C_GuildInfo)
        {
            // Guild snapshots are unicast for the character selected by this
            // session. Do not apply them to an unselected or stale player.
            if (size != sizeof(S2C_GuildInfo) || !state.characterCreated ||
                state.sessionId == 0 || state.localPlayer.id != state.sessionId) return;
            S2C_GuildInfo info{};
            memcpy(&info, data, sizeof(info));
            if (info.guildId == 0)
            {
                state.guild = GuildInfo();
                state.localPlayer.guildId = 0;
                state.localPlayer.guildName[0] = '\0';
                return;
            }
            if (info.maxMembers == 0 || info.maxMembers > MAX_GUILD_MEMBERS ||
                info.memberCount > info.maxMembers || info.level == 0 || info.level > GUILD_MAX_LEVEL ||
                !std::memchr(info.guildName, '\0', sizeof(info.guildName)) ||
                !std::memchr(info.masterName, '\0', sizeof(info.masterName))) return;
            // A full snapshot starts a new online-member list; following
            // MemberUpdate packets refill it without retaining old sessions.
            state.guild = GuildInfo();
            state.guild.id = info.guildId;
            memcpy(state.guild.name, info.guildName, sizeof(state.guild.name));
            state.guild.masterId = info.masterId;
            memcpy(state.guild.masterName, info.masterName, sizeof(state.guild.masterName));
            state.guild.memberCount = info.memberCount;
            state.guild.maxMembers = info.maxMembers;
            state.guild.level = info.level;
            state.guild.exp = info.exp;
            state.localPlayer.guildId = info.guildId;
            memcpy(state.localPlayer.guildName, info.guildName, sizeof(state.localPlayer.guildName));
        }
        else if (type == PacketType::S2C_GuildMemberUpdate)
        {
            if (size != sizeof(S2C_GuildMemberUpdate) || !state.characterCreated ||
                state.sessionId == 0 || state.localPlayer.id != state.sessionId) return;
            S2C_GuildMemberUpdate update{};
            memcpy(&update, data, sizeof(update));
            if (state.guild.id == 0 || update.guildId != state.guild.id || update.memberId == 0 ||
                update.action > 1 || update.rank > (uint8_t)GuildRank::Master ||
                !std::memchr(update.memberName, '\0', sizeof(update.memberName))) return;
            auto& members = state.guild.members;
            auto member = std::find_if(members.begin(), members.end(), [&](const GuildMemberInfo& value) {
                return value.playerId == update.memberId;
            });
            if (update.action == 0)
            {
                if (member == members.end())
                {
                    if (members.size() >= state.guild.maxMembers) return;
                    members.emplace_back();
                    member = members.end() - 1;
                }
                member->playerId = update.memberId;
                memcpy(member->name, update.memberName, sizeof(member->name));
                member->rank = (GuildRank)update.rank; // Shared wire rank, not DAL rank.
                member->isOnline = true;
                // The snapshot count includes offline members, while this
                // list contains online sessions only. Do not count it twice.
                state.guild.memberCount = std::max(state.guild.memberCount, (uint32_t)members.size());
                if (update.memberId == state.sessionId)
                {
                    member->level = state.localPlayer.level;
                    state.localPlayer.guildId = update.guildId;
                    memcpy(state.localPlayer.guildName, state.guild.name, sizeof(state.localPlayer.guildName));
                }
            }
            else if (update.memberId == state.sessionId)
            {
                state.guild = GuildInfo();
                state.localPlayer.guildId = 0;
                state.localPlayer.guildName[0] = '\0';
            }
            else if (member != members.end())
            {
                members.erase(member);
                if (state.guild.memberCount > 0) --state.guild.memberCount;
            }
        }
        else if (type == PacketType::S2C_Error)
        {
            if (size != sizeof(S2C_Error)) return;
            S2C_Error error{};
            memcpy(&error, data, sizeof(error));
            memcpy(state.lastErrorMessage, error.message, sizeof(state.lastErrorMessage));
            state.lastErrorMessage[sizeof(state.lastErrorMessage) - 1] = '\0';
            *failed = true;
        }
    };

    C2S_CreateCharacter create;
    ZeroMemory(&create, sizeof(create));
    CT2A name(m_charName);
    strncpy_s(create.name, name.m_psz, sizeof(create.name) - 1);
    create.characterClass = (uint8_t)m_selectedClass;

    PacketHeader header;
    header.type = PacketType::C2S_CreateCharacter;
    header.size = sizeof(C2S_CreateCharacter);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_CreateCharacter));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &create, sizeof(C2S_CreateCharacter));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());

    uint64_t startTime = GetTickCount64();
    while (::IsWindow(GetSafeHwnd()) && !state.characterCreated && !*failed && NetworkClient::GetInstance().IsConnected() &&
           (GetTickCount64() - startTime) < 10000)
    {
        NetworkClient::GetInstance().Update();
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
        Sleep(10);
    }

    if (!::IsWindow(GetSafeHwnd())) return;
    GetDlgItem(IDC_BTN_CREATE)->EnableWindow(TRUE);
    if (!state.characterCreated || *failed)
    {
        state.isInGame = false;
        if (*failed) AfxMessageBox(CString(state.lastErrorMessage));
        else AfxMessageBox(_T("Character selection timed out or the server disconnected."));
        return;
    }
    state.isInGame = true;
    EndDialog(IDOK);
}

void CCharacterCreateDialog::OnCbnSelchangeClassCombo()
{
    UpdateData(TRUE);
}
