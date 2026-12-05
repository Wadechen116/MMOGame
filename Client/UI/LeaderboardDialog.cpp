#include "pch.h"
#include "LeaderboardDialog.h"

IMPLEMENT_DYNAMIC(CLeaderboardDialog, CDialogEx)

CLeaderboardDialog::CLeaderboardDialog(CWnd* pParent)
    : CDialogEx(IDD_LEADERBOARD_DIALOG, pParent)
{
    m_bgBrush.CreateSolidBrush(RGB(30, 30, 30));
}

CLeaderboardDialog::~CLeaderboardDialog()
{
}

void CLeaderboardDialog::DoDataExchange(CDataExchange* pDX)
{
    CDialogEx::DoDataExchange(pDX);
    DDX_Control(pDX, IDC_LIST_LEADERBOARD, m_leaderboardList);
    DDX_Control(pDX, IDC_BTN_REFRESH, m_refreshBtn);
}

BEGIN_MESSAGE_MAP(CLeaderboardDialog, CDialogEx)
    ON_BN_CLICKED(IDC_BTN_REFRESH, &CLeaderboardDialog::OnBnClickedRefresh)
    ON_WM_CTLCOLOR()
END_MESSAGE_MAP()

BOOL CLeaderboardDialog::OnInitDialog()
{
    CDialogEx::OnInitDialog();

    m_leaderboardList.InsertColumn(0, _T("Rank"), LVCFMT_LEFT, 50);
    m_leaderboardList.InsertColumn(1, _T("Name"), LVCFMT_LEFT, 120);
    m_leaderboardList.InsertColumn(2, _T("Level"), LVCFMT_LEFT, 60);
    m_leaderboardList.InsertColumn(3, _T("EXP"), LVCFMT_LEFT, 100);
    m_leaderboardList.InsertColumn(4, _T("Guild"), LVCFMT_LEFT, 100);
    m_leaderboardList.SetExtendedStyle(LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

    RefreshLeaderboard();

    return TRUE;
}

void CLeaderboardDialog::OnBnClickedRefresh()
{
    PacketHeader header;
    header.type = PacketType::C2S_Leaderboard;
    header.size = 0;

    std::vector<char> buffer(sizeof(PacketHeader));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());

    RefreshLeaderboard();
}

HBRUSH CLeaderboardDialog::OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor)
{
    if (nCtlColor == CTLCOLOR_STATIC)
    {
        pDC->SetTextColor(RGB(200, 200, 200));
        pDC->SetBkColor(RGB(30, 30, 30));
        return (HBRUSH)m_bgBrush.GetSafeHandle();
    }
    return CDialogEx::OnCtlColor(pDC, pWnd, nCtlColor);
}

void CLeaderboardDialog::RefreshLeaderboard()
{
    m_leaderboardList.DeleteAllItems();

    auto& leaderboard = GameState::GetInstance().leaderboard;
    for (int i = 0; i < (int)leaderboard.size(); i++)
    {
        auto& entry = leaderboard[i];
        CString rank;
        rank.Format(_T("#%d"), i + 1);
        int idx = m_leaderboardList.InsertItem(i, rank);
        m_leaderboardList.SetItemText(idx, 1, CString(entry.name));

        CString level;
        level.Format(_T("%d"), entry.level);
        m_leaderboardList.SetItemText(idx, 2, level);

        CString exp;
        exp.Format(_T("%d"), entry.exp);
        m_leaderboardList.SetItemText(idx, 3, exp);

        m_leaderboardList.SetItemText(idx, 4, CString(entry.guildName));
    }
}
