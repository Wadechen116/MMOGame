// MMOGameServer --social-* and --motion-snapshot-interval CLI validation (child process). Usage: server_cli_social_tests <MMOGameServer path>
// Every case must exit 2 before any network/DB work and must never echo a --social-* value.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#else
#include <sys/wait.h>
#endif

static int g_fail = 0, g_pass = 0;
static std::string g_exe;

static int RunChild(const std::vector<std::string>& args, std::string& out)
{
    std::string cmd = "\"" + g_exe + "\"";
    for (const auto& a : args) cmd += " \"" + a + "\"";
    cmd += " 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips the outer quotes
#endif
    out.clear();
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return -1;
    char buf[512];
    while (fgets(buf, sizeof buf, p)) out += buf;
    const int st = pclose(p);
#ifdef _WIN32
    return st;
#else
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
}

// Marker strings: none of them may appear in the child's output.
static const char* kSecrets[] = { "SOCCA_MARK_ca.pem", "SOCCERT_MARK_cert.pem", "SOCKEY_MARK_key.pem", "10.77.66.55", "48113", "777000111", "888000222", "999000333" };

static std::vector<std::string> SocialAll()
{
    return { "--social-ip", "10.77.66.55", "--social-port", "48113", "--social-node-id", "777000111", "--social-boot-id", "888000222",
             "--social-ca", "SOCCA_MARK_ca.pem", "--social-cert", "SOCCERT_MARK_cert.pem", "--social-key", "SOCKEY_MARK_key.pem",
             "--social-world-id", "999000333" };
}
static std::vector<std::string> RegistryAll()
{
    return { "--db", "server_cli_social_never_opened.db", "--port", "45991", "--node-id", "5", "--boot-id", "6", "--registry", "127.0.0.1:1",
             "--registry-node-id", "7", "--registry-ca", "rc.pem", "--registry-cert", "rcert.pem", "--registry-key", "rkey.pem",
             "--advertise-ip", "127.0.0.1", "--registry-wait-ms", "1000" };
}
static std::vector<std::string> Cat(std::vector<std::string> a, const std::vector<std::string>& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static std::vector<std::string> Without(std::vector<std::string> v, const std::string& flag)
{
    for (size_t i = 0; i + 1 < v.size(); i++) if (v[i] == flag) { v.erase(v.begin() + i, v.begin() + i + 2); break; }
    return v;
}
static std::vector<std::string> With(std::vector<std::string> v, const std::string& flag, const std::string& value)
{
    for (size_t i = 0; i + 1 < v.size(); i++) if (v[i] == flag) v[i + 1] = value;
    return v;
}

static bool g_featureBuilt = true;

// Usage intentionally names argv[0]. Exclude only that exact program token
// from the privacy oracle; a marker elsewhere (including another line) must
// still fail. This lets build directories contain the tested bad value.
static std::string WithoutUsageProgram(std::string output, const std::string& program)
{
    const std::string prefix = "Usage: ";
    size_t from = 0;
    while ((from = output.find(prefix, from)) != std::string::npos)
    {
        const size_t begin = from + prefix.size(), end = begin + program.size();
        if ((from == 0 || output[from - 1] == '\n') && output.compare(begin, program.size(), program) == 0 &&
            end < output.size() && output[end] == ' ')
        {
            output.erase(begin, program.size());
            break;
        }
        from += prefix.size();
    }
    return output;
}

static void PrivacyOracleControls()
{
    const std::string program = "/owned/build-3/SOCKEY_MARK_key.pem/MMOGameServer";
    const std::string usage = "Usage: " + program + " [--motion-snapshot-interval 1-4]\n";
    const bool controls[] = {
        WithoutUsageProgram(usage, program).find("-3") == std::string::npos,
        WithoutUsageProgram(usage, program).find("SOCKEY_MARK_key.pem") == std::string::npos,
        WithoutUsageProgram(usage + "rejected -3\n", program).find("-3") != std::string::npos,
        WithoutUsageProgram("leaked SOCKEY_MARK_key.pem\n" + usage, program).find("SOCKEY_MARK_key.pem") != std::string::npos,
        WithoutUsageProgram("prefix " + usage, program).find("-3") != std::string::npos,
        WithoutUsageProgram("Usage: " + program + "-extra [options]\n", program).find("-3") != std::string::npos
    };
    for (const bool ok : controls)
    {
        if (ok) ++g_pass;
        else { ++g_fail; std::puts("FAIL privacy oracle control"); }
    }
}

static void Expect(const char* name, const std::vector<std::string>& args, const char* mustContain)
{
    std::string out;
    const int code = RunChild(args, out);
    bool ok = code == 2;
    const auto diagnostics = WithoutUsageProgram(out, g_exe);
    for (const char* s : kSecrets) if (diagnostics.find(s) != std::string::npos) { ok = false; printf("  leaked marker %s\n", s); }
    if (mustContain && out.find(mustContain) == std::string::npos) ok = false;
    printf("[%s] %s (exit %d)\n", ok ? "PASS" : "FAIL", name, code);
    if (!ok) { printf("  output: %s\n", out.c_str()); g_fail++; } else g_pass++;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: server_cli_social_tests <MMOGameServer>\n"); return 2; }
    g_exe = argv[1];
    PrivacyOracleControls();
    {
        std::string out;
        RunChild(SocialAll(), out);
        g_featureBuilt = out.find("no Map social worker") == std::string::npos;
        printf("feature MMO_HAVE_MAP_SOCIAL_WORKER in binary: %s\n", g_featureBuilt ? "yes" : "no");
    }
    const auto reg = RegistryAll();
    const auto all = SocialAll();
    const char* gate = "no Map social worker";
    if (!g_featureBuilt)
    {
        Expect("unbuilt: full social + registry refused", Cat(reg, all), gate);
        Expect("unbuilt: single flag refused", { "--social-world-id", "999000333" }, gate);
    }
    else
    {
        const char* flags[] = { "--social-ip", "--social-port", "--social-node-id", "--social-boot-id", "--social-ca", "--social-cert", "--social-key", "--social-world-id" };
        for (const char* f : flags)
            Expect((std::string("partial: missing ") + f).c_str(), Cat(reg, Without(all, f)), "needs all of");
        Expect("partial: only key", Cat(reg, { "--social-key", "SOCKEY_MARK_key.pem" }), "needs all of");
        Expect("no registry: full social", Cat({ "--db", "x.db" }, all), "requires full registered mode");
        // Partial registry + full social: social passes, registry block refuses (exit 2, no echo).
        Expect("partial registry + full social", Cat(Without(reg, "--registry-key"), all), "[REGISTRY]");
    }
    // Bad values are usage errors in every build (parse stage).
    const std::pair<const char*, const char*> bad[] = {
        { "--social-ip", "localhost" }, { "--social-ip", "::1" }, { "--social-ip", "1.2.3" }, { "--social-ip", "1.2.3.256" },
        { "--social-ip", "01.2.3.4" }, { "--social-ip", "1.2.3.4.5" }, { "--social-ip", "" },
        { "--social-port", "0" }, { "--social-port", "65536" }, { "--social-port", "x" },
        { "--social-world-id", "0" }, { "--social-world-id", "9223372036854775808" }, { "--social-world-id", "-1" },
        { "--social-node-id", "0" }, { "--social-boot-id", "0" }, { "--social-ca", "" } };
    for (const auto& b : bad)
        Expect((std::string("bad value ") + b.first + "=" + b.second).c_str(), Cat(reg, With(all, b.first, b.second)), "Usage:");
    Expect("flag without value", Cat(reg, { "--social-world-id" }), "Usage:");
    // --motion-snapshot-interval: 1..4, decimal digits only; anything else exits 2 at parse time and the usage line
    // echoes argv[0] only (never the bad value).
    const char* badIv[] = { "0", "5", "44444", "-3", "+2", "2x9", "", "x", "99999999999999999999" };
    for (const char* v : badIv)
    {
        std::string out;
        const int code = RunChild({ "--db", "server_cli_iv_never_opened.db", "--motion-snapshot-interval", v }, out);
        bool ok = code == 2 && out.find("Usage:") != std::string::npos && out.find("--motion-snapshot-interval 1-4") != std::string::npos;
        if (std::string(v).size() >= 2 && WithoutUsageProgram(out, g_exe).find(v) != std::string::npos) ok = false;
        printf("[%s] bad --motion-snapshot-interval '%s' (exit %d)\n", ok ? "PASS" : "FAIL", v, code);
        if (!ok) { printf("  output: %s\n", out.c_str()); g_fail++; } else g_pass++;
    }
    Expect("--motion-snapshot-interval without value", { "--db", "server_cli_iv_never_opened.db", "--motion-snapshot-interval" }, "Usage:");
    printf("server_cli_social_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
