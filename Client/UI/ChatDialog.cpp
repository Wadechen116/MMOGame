#include "pch.h"
#include "ChatDialog.h"

IMPLEMENT_DYNAMIC(CChatDialog, CDialogEx)

CChatDialog::CChatDialog(CWnd* pParent)
    : CDialogEx(IDD_CHAT_DIALOG, pParent)
    , m_selectedChannel(0)
{
    m_bgBrush.CreateSolidBrush(RGB(30, 30, 30));
}

CChatDialog::~CChatDialog()
{
}

void CChatDialog::DoDataExchange(CDataExchange* pDX)
{
    CDialogEx::DoDataExchange(pDX);
    DDX_Control(pDX, IDC_EDIT_CHAT_HISTORY, m_chatHistory);
    DDX_Control(pDX, IDC_EDIT_CHAT_INPUT, m_chatInput);
    DDX_Control(pDX, IDC_COMBO_CHANNEL, m_channelCombo);
    DDX_Control(pDX, IDC_BTN_SEND, m_sendBtn);
    DDX_CBIndex(pDX, IDC_COMBO_CHANNEL, m_selectedChannel);
}

BEGIN_MESSAGE_MAP(CChatDialog, CDialogEx)
    ON_BN_CLICKED(IDC_BTN_SEND, &CChatDialog::OnBnClickedSend)
    ON_CBN_SELCHANGE(IDC_COMBO_CHANNEL, &CChatDialog::OnCbnSelchangeChannel)
    ON_WM_CTLCOLOR()
END_MESSAGE_MAP()

BOOL CChatDialog::OnInitDialog()
{
    CDialogEx::OnInitDialog();

    m_channelCombo.AddString(_T("Normal"));
    m_channelCombo.AddString(_T("Guild"));
    m_channelCombo.AddString(_T("Party"));
    m_channelCombo.AddString(_T("Whisper"));
    m_channelCombo.SetCurSel(0);

    return TRUE;
}

void CChatDialog::OnBnClickedSend()
{
    CString input;
    m_chatInput.GetWindowText(input);

    if (input.GetLength() == 0) return;

    ChatChannel channel;
    switch (m_selectedChannel)
    {
    case 1: channel = ChatChannel::Guild; break;
    case 2: channel = ChatChannel::Party; break;
    case 3: channel = ChatChannel::Whisper; break;
    default: channel = ChatChannel::Normal; break;
    }

    if (GameState::GetInstance().socialReady && (channel == ChatChannel::Guild || channel == ChatChannel::Whisper))
    {
        C2S_SocialPublish publish{};
        publish.scope = channel == ChatChannel::Whisper ? 1 : 2;
        CString message = input;
        if (publish.scope == 1)
        {
            const int colon = input.Find(_T(':'));
            if (colon <= 0) { AfxMessageBox(_T("Use recipient: message for whispers.")); return; }
            CString recipient = input.Left(colon); recipient.Trim();
            message = input.Mid(colon+1); message.Trim();
            CT2A name(recipient,CP_UTF8);
            if (strlen(name.m_psz) >= sizeof publish.targetName) { AfxMessageBox(_T("Invalid recipient name.")); return; }
            memcpy(publish.targetName,name.m_psz,strlen(name.m_psz));
        }
        CT2A text(message,CP_UTF8);
        const size_t length = strlen(text.m_psz);
        if (length == 0 || length > sizeof publish.text) { AfxMessageBox(_T("Message is empty or too long.")); return; }
        publish.textLength = static_cast<uint16_t>(length);
        memcpy(publish.text,text.m_psz,length);
        if (!SocialPlayerRules::Valid(publish)) { AfxMessageBox(_T("Invalid message or recipient name.")); return; }
        const PacketHeader header{PacketType::C2S_SocialPublish,sizeof publish};
        std::vector<char> bytes(sizeof header+sizeof publish);
        memcpy(bytes.data(),&header,sizeof header); memcpy(bytes.data()+sizeof header,&publish,sizeof publish);
        NetworkClient::GetInstance().Send(bytes.data(),bytes.size());
        // Guild delivery includes the sender's durable mailbox, so wait for it.
        if (channel == ChatChannel::Whisper)
            GameState::GetInstance().AddChatMessage(channel,GameState::GetInstance().sessionId,
                CString(GameState::GetInstance().localPlayer.name),input);
        m_chatInput.SetWindowText(_T(""));
        return;
    }
    if (channel == ChatChannel::Guild)
    {
        C2S_GuildChat chat;
        ZeroMemory(&chat, sizeof(chat));
        CT2A msg(input);
        strncpy_s(chat.message, msg.m_psz, sizeof(chat.message) - 1);

        PacketHeader header;
        header.type = PacketType::C2S_GuildChat;
        header.size = sizeof(C2S_GuildChat);

        std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_GuildChat));
        memcpy(buffer.data(), &header, sizeof(PacketHeader));
        memcpy(buffer.data() + sizeof(PacketHeader), &chat, sizeof(C2S_GuildChat));
        NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
    }
    else
    {
        C2S_Chat chat;
        ZeroMemory(&chat, sizeof(chat));
        chat.channel = (uint8_t)channel;
        CT2A msg(input);
        strncpy_s(chat.message, msg.m_psz, sizeof(chat.message) - 1);

        PacketHeader header;
        header.type = PacketType::C2S_Chat;
        header.size = sizeof(C2S_Chat);

        std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_Chat));
        memcpy(buffer.data(), &header, sizeof(PacketHeader));
        memcpy(buffer.data() + sizeof(PacketHeader), &chat, sizeof(C2S_Chat));
        NetworkClient::GetInstance().Send(buffer.data(), buffer.size());
    }

    GameState::GetInstance().AddChatMessage(channel, GameState::GetInstance().sessionId,
        CString(GameState::GetInstance().localPlayer.name), input);

    m_chatInput.SetWindowText(_T(""));
}

void CChatDialog::OnCbnSelchangeChannel()
{
    UpdateData(TRUE);
    m_chatInput.SetCueBanner(m_selectedChannel == 3 ? _T("Recipient: message") : _T("Message"));
}

HBRUSH CChatDialog::OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor)
{
    if (nCtlColor == CTLCOLOR_EDIT || nCtlColor == CTLCOLOR_STATIC)
    {
        pDC->SetTextColor(RGB(200, 200, 200));
        pDC->SetBkColor(RGB(30, 30, 30));
        return (HBRUSH)m_bgBrush.GetSafeHandle();
    }
    return CDialogEx::OnCtlColor(pDC, pWnd, nCtlColor);
}
