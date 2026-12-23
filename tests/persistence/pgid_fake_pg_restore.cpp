// TEST-ONLY fake "pg_restore.exe" for the RestoreAndVerify deadline negative controls (pg_offline_identity_tests).
// The test copies this binary to <dir>\pg_restore.exe where <dir> ends with "fake_<mode>". Every process it starts
// appends its PID to <dir>\pids.txt so the test can prove that no process of the tree survives.
//   noread     never reads stdin; also starts a grandchild (same exe, arg "child") that sleeps forever
//   readstall  reads 64 KiB of stdin, then stalls forever
//   closeearly closes stdin at once and exits 0
//   flood      never reads stdin; writes to stderr forever
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

static std::wstring g_dir;
static void NotePid(DWORD pid)
{
    FILE* f = _wfopen((g_dir + L"\\pids.txt").c_str(), L"ab");
    if (!f) return;
    std::fprintf(f, "%lu\n", static_cast<unsigned long>(pid));
    std::fclose(f);
}

int wmain(int argc, wchar_t** argv)
{
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring exe(self);
    g_dir = exe.substr(0, exe.find_last_of(L'\\'));
    const std::wstring mode = g_dir.substr(g_dir.rfind(L"fake_") + 5);
    if (argc > 1 && std::wstring(argv[1]) == L"child") {
        Sleep(INFINITE);
        return 0;
    }
    NotePid(GetCurrentProcessId());
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), err = GetStdHandle(STD_ERROR_HANDLE);
    if (mode == L"noread") {
        std::wstring cmd = L"\"" + exe + L"\" child";
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(0);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            NotePid(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        Sleep(INFINITE);
    } else if (mode == L"readstall") {
        static char b[65536];
        DWORD total = 0, got = 0;
        while (total < sizeof b && ReadFile(in, b, sizeof b - total, &got, nullptr) && got > 0) total += got;
        Sleep(INFINITE);
    } else if (mode == L"closeearly") {
        CloseHandle(in);
        return 0;
    } else if (mode == L"flood") {
        static char b[4096];
        for (auto& c : b) c = 'x';
        DWORD w = 0;
        for (;;)
            if (!WriteFile(err, b, sizeof b, &w, nullptr)) Sleep(10);
    }
    return 3;
}
