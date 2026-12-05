#include "pch.h"
#include "InventoryDialog.h"

IMPLEMENT_DYNAMIC(CInventoryDialog, CDialogEx)

CInventoryDialog::CInventoryDialog(CWnd* pParent)
    : CDialogEx(IDD_INVENTORY_DIALOG, pParent)
    , m_selectedIndex(-1)
{
    m_bgBrush.CreateSolidBrush(RGB(30, 30, 30));
}

CInventoryDialog::~CInventoryDialog()
{
}

void CInventoryDialog::DoDataExchange(CDataExchange* pDX)
{
    CDialogEx::DoDataExchange(pDX);
    DDX_Control(pDX, IDC_LIST_INVENTORY, m_inventoryList);
    DDX_Control(pDX, IDC_BTN_USE, m_useBtn);
    DDX_Control(pDX, IDC_BTN_EQUIP, m_equipBtn);
    DDX_Control(pDX, IDC_STATIC_ITEM_INFO, m_itemInfo);
}

BEGIN_MESSAGE_MAP(CInventoryDialog, CDialogEx)
    ON_BN_CLICKED(IDC_BTN_USE, &CInventoryDialog::OnBnClickedUseItem)
    ON_BN_CLICKED(IDC_BTN_EQUIP, &CInventoryDialog::OnBnClickedEquipItem)
    ON_NOTIFY(LVN_ITEMCHANGED, IDC_LIST_INVENTORY, &CInventoryDialog::OnLvnItemchangedList)
    ON_WM_CTLCOLOR()
END_MESSAGE_MAP()

BOOL CInventoryDialog::OnInitDialog()
{
    CDialogEx::OnInitDialog();

    m_inventoryList.InsertColumn(0, _T("Slot"), LVCFMT_LEFT, 40);
    m_inventoryList.InsertColumn(1, _T("Name"), LVCFMT_LEFT, 120);
    m_inventoryList.InsertColumn(2, _T("Type"), LVCFMT_LEFT, 60);
    m_inventoryList.InsertColumn(3, _T("Rarity"), LVCFMT_LEFT, 70);
    m_inventoryList.InsertColumn(4, _T("Qty"), LVCFMT_LEFT, 40);
    m_inventoryList.InsertColumn(5, _T("ATK"), LVCFMT_LEFT, 40);
    m_inventoryList.InsertColumn(6, _T("DEF"), LVCFMT_LEFT, 40);

    m_inventoryList.SetExtendedStyle(LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

    RefreshInventory();

    return TRUE;
}

void CInventoryDialog::OnBnClickedUseItem()
{
    if (m_selectedIndex < 0 || m_selectedIndex >= (int)GameState::GetInstance().inventory.size()) return;

    auto& item = GameState::GetInstance().inventory[m_selectedIndex];
    if (item.itemId == 0) return;

    C2S_UseItem useItem;
    ZeroMemory(&useItem, sizeof(useItem));
    useItem.itemId = item.itemId;
    useItem.targetId = GameState::GetInstance().sessionId;

    PacketHeader header;
    header.type = PacketType::C2S_UseItem;
    header.size = sizeof(C2S_UseItem);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_UseItem));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &useItem, sizeof(C2S_UseItem));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
}

void CInventoryDialog::OnBnClickedEquipItem()
{
    if (m_selectedIndex < 0 || m_selectedIndex >= (int)GameState::GetInstance().inventory.size()) return;

    auto& item = GameState::GetInstance().inventory[m_selectedIndex];
    if (item.itemId == 0) return;

    C2S_EquipItem equip;
    ZeroMemory(&equip, sizeof(equip));
    equip.itemId = item.itemId;

    PacketHeader header;
    header.type = PacketType::C2S_EquipItem;
    header.size = sizeof(C2S_EquipItem);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_EquipItem));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &equip, sizeof(C2S_EquipItem));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
}

void CInventoryDialog::OnLvnItemchangedList(NMHDR *pNMHDR, LRESULT *pResult)
{
    LPNMLISTVIEW pNMLV = reinterpret_cast<LPNMLISTVIEW>(pNMHDR);
    m_selectedIndex = pNMLV->iItem;

    if (m_selectedIndex >= 0 && m_selectedIndex < (int)GameState::GetInstance().inventory.size())
    {
        auto& item = GameState::GetInstance().inventory[m_selectedIndex];
        if (item.itemId > 0)
        {
            CString info;
            info.Format(_T("%s\nType: %s\nRarity: %s\nATK: +%d\nDEF: +%d"),
                CString(item.name), GetTypeName(item.type), GetRarityName(item.rarity),
                item.attackBonus, item.defenseBonus);
            m_itemInfo.SetWindowText(info);
        }
    }

    *pResult = 0;
}

HBRUSH CInventoryDialog::OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor)
{
    if (nCtlColor == CTLCOLOR_STATIC)
    {
        pDC->SetTextColor(RGB(200, 200, 200));
        pDC->SetBkColor(RGB(30, 30, 30));
        return (HBRUSH)m_bgBrush.GetSafeHandle();
    }
    return CDialogEx::OnCtlColor(pDC, pWnd, nCtlColor);
}

void CInventoryDialog::RefreshInventory()
{
    m_inventoryList.DeleteAllItems();

    auto& state = GameState::GetInstance();
    for (int i = 0; i < (int)state.inventory.size(); i++)
    {
        auto& item = state.inventory[i];
        if (item.itemId == 0) continue;

        CString slot;
        slot.Format(_T("%d"), i + 1);
        int idx = m_inventoryList.InsertItem(i, slot);
        m_inventoryList.SetItemText(idx, 1, CString(item.name));
        m_inventoryList.SetItemText(idx, 2, GetTypeName(item.type));
        m_inventoryList.SetItemText(idx, 3, GetRarityName(item.rarity));

        CString qty;
        qty.Format(_T("%d"), item.quantity);
        m_inventoryList.SetItemText(idx, 4, qty);

        CString atk;
        atk.Format(_T("+%d"), item.attackBonus);
        m_inventoryList.SetItemText(idx, 5, atk);

        CString def;
        def.Format(_T("+%d"), item.defenseBonus);
        m_inventoryList.SetItemText(idx, 6, def);
    }
}

COLORREF CInventoryDialog::GetRarityColor(uint8_t rarity)
{
    switch ((ItemRarity)rarity)
    {
    case ItemRarity::Common: return RGB(200, 200, 200);
    case ItemRarity::Uncommon: return RGB(50, 200, 50);
    case ItemRarity::Rare: return RGB(50, 100, 255);
    case ItemRarity::Epic: return RGB(180, 50, 255);
    case ItemRarity::Legendary: return RGB(255, 150, 0);
    default: return RGB(255, 255, 255);
    }
}

CString CInventoryDialog::GetRarityName(uint8_t rarity)
{
    switch ((ItemRarity)rarity)
    {
    case ItemRarity::Common: return _T("Common");
    case ItemRarity::Uncommon: return _T("Uncommon");
    case ItemRarity::Rare: return _T("Rare");
    case ItemRarity::Epic: return _T("Epic");
    case ItemRarity::Legendary: return _T("Legendary");
    default: return _T("Unknown");
    }
}

CString CInventoryDialog::GetTypeName(uint8_t type)
{
    switch ((ItemType)type)
    {
    case ItemType::Weapon: return _T("Weapon");
    case ItemType::Armor: return _T("Armor");
    case ItemType::Helmet: return _T("Helmet");
    case ItemType::Shield: return _T("Shield");
    case ItemType::Potion: return _T("Potion");
    case ItemType::Scroll: return _T("Scroll");
    case ItemType::Material: return _T("Material");
    default: return _T("Unknown");
    }
}
