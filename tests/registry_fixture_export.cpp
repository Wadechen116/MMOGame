// Exports ONLY freshly generated test credentials for process-level fixtures.
// Never reads production credentials; the internal source fixture cleans its
// own temporary directory. Caller owns the existing empty destination directory.
#include "RegistryDaemonTlsFixture.h"

#include <cstdio>
#include <filesystem>
#include <system_error>

int main(int argc,char** argv)
{
    if (argc!=2) {
        std::fputs("Usage: registry_fixture_export EXISTING_EMPTY_TEST_DIRECTORY\n",stderr);
        return 2;
    }
    try {
        const std::filesystem::path directory(argv[1]);
        std::error_code error;
        const auto status=std::filesystem::symlink_status(directory,error);
        if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status) ||
            !std::filesystem::is_empty(directory,error) || error) {
            std::fputs("Test fixture destination must be an existing empty directory\n",stderr);
            return 2;
        }
        mmo_test::registry_daemon_tls::Fixtures fixtures;
        const auto server=fixtures.Tls(1);
        std::filesystem::copy_file(server.caFile,directory/"ca.crt");
        for (unsigned node=1;node<=3;++node) {
            const auto tls=fixtures.Tls(node);
            const std::string prefix="node"+std::to_string(node);
            const auto certificate=directory/(prefix+".crt");
            const auto key=directory/(prefix+".key");
            std::filesystem::copy_file(tls.certificateFile,certificate);
            std::filesystem::copy_file(tls.privateKeyFile,key);
#ifndef _WIN32
            // Test keys still receive owner-only permissions on POSIX. Windows
            // inherits access from the caller's private temporary directory.
            std::filesystem::permissions(key,std::filesystem::perms::owner_read|
                std::filesystem::perms::owner_write,std::filesystem::perm_options::replace);
#endif
        }
        std::puts("PASS exported generated test-only Registry TLS fixture");
        return 0;
    } catch (...) {
        // Files/commands/configuration are not included in diagnostics.
        std::fputs("Test certificate fixture export failed\n",stderr);
        return 1;
    }
}
