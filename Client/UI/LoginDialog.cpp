#include "pch.h"
#include "LoginDialog.h"
#include "../Network/NetworkClient.h"
#include "../Core/GameState.h"

IMPLEMENT_DYNAMIC(CLoginDialog, CDialogEx)

CLoginDialog::CLoginDialog(CWnd* pParent)
    : CDialogEx(IDD_LOGIN_DIALOG, pParent)
    , m_isLogin(true)
    , m_isConnected(false)
{
    m_serverIp = _T("127.0.0.1");
}

CLoginDialog::~CLoginDialog()
{
}

void CLoginDialog::DoDataExchange(CDataExchange* pDX)
{
    CDialogEx::DoDataExchange(pDX);
    DDX_Text(pDX, IDC_EDIT_USERNAME, m_username);
    DDX_Text(pDX, IDC_EDIT_PASSWORD, m_password);
    DDX_Text(pDX, IDC_EDIT_SERVER_IP, m_serverIp);
    DDX_Control(pDX, IDC_STATUS, m_statusText);
}

BEGIN_MESSAGE_MAP(CLoginDialog, CDialogEx)
    ON_BN_CLICKED(IDC_BTN_LOGIN, &CLoginDialog::OnBnClickedLogin)
    ON_BN_CLICKED(IDC_BTN_REGISTER, &CLoginDialog::OnBnClickedRegister)
    ON_BN_CLICKED(IDC_BTN_CONNECT, &CLoginDialog::OnBnClickedConnect)
END_MESSAGE_MAP()

void CLoginDialog::OnBnClickedConnect()
{
    UpdateData(TRUE);

    CT2A serverIp(m_serverIp);
    if (NetworkClient::GetInstance().Connect(serverIp.m_psz, SERVER_PORT))
    {
        m_isConnected = true;
        m_statusText.SetWindowText(_T("Connected to server"));
    }
    else
    {
        m_statusText.SetWindowText(_T("Failed to connect"));
    }
}

void CLoginDialog::OnBnClickedLogin()
{
    if (!m_isConnected)
    {
        OnBnClickedConnect();
        if (!m_isConnected) return;
    }

    UpdateData(TRUE);

    auto& state = GameState::GetInstance();
    state.loginResponseReceived = false;
    state.loginSuccess = false;

    NetworkClient::GetInstance().onReceive = [&state](PacketType type, const char* data, size_t size) {
        if (type == PacketType::S2C_LoginResult)
        {
            S2C_LoginResult* result = (S2C_LoginResult*)data;
            if (result->success)
            {
                state.sessionId = result->accountId;
                state.loginSuccess = true;
            }
            else
            {
                CString msg(result->message);
                AfxMessageBox(msg);
            }
            state.loginResponseReceived = true;
        }
        else if (type == PacketType::S2C_RegisterResult)
        {
            S2C_LoginResult* result = (S2C_LoginResult*)data;
            if (result->success)
            {
                AfxMessageBox(_T("Registration successful! You can now login."));
            }
        }
        else if (type == PacketType::S2C_Error)
        {
            S2C_Error* err = (S2C_Error*)data;
            AfxMessageBox(CString(err->message));
        }
    };

    NetworkClient::GetInstance().onDisconnect = []() {
        GameState::GetInstance().isLoggedIn = false;
        GameState::GetInstance().isInGame = false;
    };

    C2S_Login login;
    ZeroMemory(&login, sizeof(login));
    CT2A username(m_username);
    CT2A password(m_password);
    strncpy_s(login.username, username.m_psz, sizeof(login.username) - 1);
    strncpy_s(login.password, password.m_psz, sizeof(login.password) - 1);

    PacketHeader header;
    header.type = PacketType::C2S_Login;
    header.size = sizeof(C2S_Login);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_Login));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &login, sizeof(C2S_Login));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());

    uint64_t startTime = GetTickCount64();
    while (!state.loginResponseReceived && (GetTickCount64() - startTime) < 5000)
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

    if (state.loginSuccess)
    {
        state.isLoggedIn = true;
        EndDialog(IDOK);
    }
    else if (!state.loginResponseReceived)
    {
        AfxMessageBox(_T("Login timed out. Please check server connection."));
    }
}

void CLoginDialog::OnBnClickedRegister()
{
    if (!m_isConnected)
    {
        OnBnClickedConnect();
        if (!m_isConnected) return;
    }

    UpdateData(TRUE);

    bool responseReceived = false;
    bool success = false;

    NetworkClient::GetInstance().onReceive = [&responseReceived, &success](PacketType type, const char* data, size_t size) {
        if (type == PacketType::S2C_RegisterResult)
        {
            S2C_LoginResult* result = (S2C_LoginResult*)data;
            if (result->success)
            {
                success = true;
            }
            else
            {
                AfxMessageBox(CString(result->message));
            }
            responseReceived = true;
        }
        else if (type == PacketType::S2C_LoginResult)
        {
            S2C_LoginResult* result = (S2C_LoginResult*)data;
            if (result->success)
            {
                GameState::GetInstance().sessionId = result->accountId;
                GameState::GetInstance().isLoggedIn = true;
            }
        }
        else if (type == PacketType::S2C_Error)
        {
            S2C_Error* err = (S2C_Error*)data;
            AfxMessageBox(CString(err->message));
        }
    };

    C2S_Register reg;
    ZeroMemory(&reg, sizeof(reg));
    CT2A username(m_username);
    CT2A password(m_password);
    strncpy_s(reg.username, username.m_psz, sizeof(reg.username) - 1);
    strncpy_s(reg.password, password.m_psz, sizeof(reg.password) - 1);
    strncpy_s(reg.email, "player@mmo.com", sizeof(reg.email) - 1);

    PacketHeader header;
    header.type = PacketType::C2S_Register;
    header.size = sizeof(C2S_Register);

    std::vector<char> buffer(sizeof(PacketHeader) + sizeof(C2S_Register));
    memcpy(buffer.data(), &header, sizeof(PacketHeader));
    memcpy(buffer.data() + sizeof(PacketHeader), &reg, sizeof(C2S_Register));
    NetworkClient::GetInstance().Send(buffer.data(), buffer.size());

    uint64_t startTime = GetTickCount64();
    while (!responseReceived && (GetTickCount64() - startTime) < 5000)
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

    if (success)
    {
        AfxMessageBox(_T("Registration successful! You can now login."));
    }
    else if (!responseReceived)
    {
        AfxMessageBox(_T("Registration timed out. Please check server connection."));
    }
}
