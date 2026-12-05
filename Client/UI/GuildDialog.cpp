#include "pch.h"
#include "GuildDialog.h"

IMPLEMENT_DYNAMIC(CGuildDialog, CDialogEx)

CGuildDialog::CGuildDialog(CWnd* pParent)
    : CDialogEx(IDD_GUILD_DIALOG, pParent)
{
    m_bgBrush.CreateSolidBrush(RGB(30, 30, 30));
}

CGuildDialog::~CGuildDialog()
{
}

void CGuildDialog::DoDataExchange(CDataExchange* pDX)
{
    CDialogEx::DoDataExchange(pDX);
    DDX_Control(pDX, IDC_EDIT_GUILD_NAME, m_guildNameEdit);
    DDX_Control(pDX, IDC_BTN_CREATE_GUILD, m_createBtn);
    DDX_Control(pDX, IDC_BTN_LEAVE_GUILD, m_leaveBtn);
    DDX_Control(pDX, IDC_LIST_MEMBERS, m_memberList);
    DDX_Control(pDX, IDC_STATIC_GUILD_INFO, m_guildInfo);
}

BEGIN_MESSAGE_MAP(CGuildDialog, CDialogEx)
    ON_BN_CLICKED(IDC_BTN_CREATE_GUILD, &CGuildDialog::OnBnClickedCreateGuild)
    ON_BN_CLICKED(IDC_BTN_LEAVE_GUILD, &CGuildDialog::OnBnClickedLeaveGuild)
    ON_NOTIFY(LVN_ITEMCHANGED, IDC_LIST_MEMBERS, &CGuildDialog::OnLvnItemchangedList)
    ON_WM_CTLCOLOR()
END_MESSAGE_MAP()

BOOL CGuildDialog::OnInitDialog()
{
    CDialogEx::OnInitDialog();

    m_memberList.InsertColumn(0, _T("Name"), LVCFMT_LEFT, 120);
    m_memberList.InsertColumn(1, _T("Rank"), LVCFMT_LEFT, 80);
    m_memberList.InsertColumn(2, _T("Level"), LVCFMT_LEFT, 50);
    m_memberList.InsertColumn(3, _T("Status"), LVCFMT_LEFT, 60);
    m_memberList.SetExtendedStyle(LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

    RefreshGuildInfo();

    return TRUE;
}

void CGuildDialog::OnBnClickedCreateGuild()
{
    if (GameState::GetInstance().guild.id != 0) return;

    CString name;
    m_guildNameEdit.GetWindowText(name);

    if (name.GetLength() == 0)
    {
        AfxMessageBox(_T("Please enter a guild name"));
        return;
    }

    C2S_GuildCreate create;
    ZeroMemory(&create, sizeof(create));
    CT2A guildName(name);
    strncpy_s(create.guildName, guildName.m_psz, sizeof(create.guildName) - 1);

    PacketHeader header;
    header.type = PacketType::C2S_GuildCreate;
    header.size = sizeof(C2S_GuildCreate);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_GuildCreate));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &create, sizeof(C2S_GuildCreate));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
}

void CGuildDialog::OnBnClickedLeaveGuild()
{
    if (GameState::GetInstance().guild.id == 0) return;

    PacketHeader header;
    header.type = PacketType::C2S_GuildLeave;
    header.size = 0;

    std::vector<char> buffer(sizeof(PacketHeader));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
}

void CGuildDialog::OnLvnItemchangedList(NMHDR *pNMHDR, LRESULT *pResult)
{
    *pResult = 0;
}

HBRUSH CGuildDialog::OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor)
{
    if (nCtlColor == CTLCOLOR_STATIC)
    {
        pDC->SetTextColor(RGB(200, 200, 200));
        pDC->SetBkColor(RGB(30, 30, 30));
        return (HBRUSH)m_bgBrush.GetSafeHandle();
    }
    return CDialogEx::OnCtlColor(pDC, pWnd, nCtlColor);
}

void CGuildDialog::RefreshGuildInfo()
{
    if (!::IsWindow(GetSafeHwnd())) return;
    const auto& guild = GameState::GetInstance().guild;
    const bool hasGuild = guild.id != 0;
    m_createBtn.EnableWindow(!hasGuild);
    m_leaveBtn.EnableWindow(hasGuild);
    m_guildNameEdit.EnableWindow(!hasGuild);

    CString info;
    if (hasGuild)
    {
        info.Format(_T("Guild: %s\nLevel: %d\nMembers: %d / %d\nMaster: %s"),
            CString(guild.name), guild.level, guild.memberCount, guild.maxMembers,
            CString(guild.masterName));
    }
    else
    {
        info = _T("No Guild\nEnter a name to create a guild.");
    }
    m_guildInfo.SetWindowText(info);

    RefreshMembers();
}

void CGuildDialog::RefreshMembers()
{
    m_memberList.DeleteAllItems();

    auto& guild = GameState::GetInstance().guild;
    for (int i = 0; i < (int)guild.members.size(); i++)
    {
        auto& member = guild.members[i];
        int idx = m_memberList.InsertItem(i, CString(member.name));
        m_memberList.SetItemText(idx, 1, GetRankName(member.rank));

        CString level;
        level.Format(_T("%d"), member.level);
        m_memberList.SetItemText(idx, 2, level);

        m_memberList.SetItemText(idx, 3, member.isOnline ? _T("Online") : _T("Offline"));
    }
}

CString CGuildDialog::GetRankName(GuildRank rank)
{
    switch (rank)
    {
    case GuildRank::Master: return _T("Master");
    case GuildRank::ViceMaster: return _T("Vice Master");
    case GuildRank::Officer: return _T("Officer");
    default: return _T("Member");
    }
}
