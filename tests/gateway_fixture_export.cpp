// Fresh test-only CA and four exact-SAN node leaves. No production credential input.
#include "SocialTlsFixture.h"
#include <cstdio>
#include <filesystem>
#include <system_error>

int main(int argc, char** argv)
{
    unsigned nodeCount = 4;
    if (argc == 4 && std::string(argv[2]) == "--nodes" && std::string(argv[3]).size() == 1 &&
        argv[3][0] >= '4' && argv[3][0] <= '8') nodeCount = unsigned(argv[3][0]-'0');
    else if (argc != 2) {
        std::fputs("Usage: gateway_fixture_export EXISTING_EMPTY_TEST_DIRECTORY [--nodes 4..8]\n", stderr);
        return 2;
    }
    try {
        namespace tls = mmo_test::social_tls;
        const std::filesystem::path directory(argv[1]);
        std::error_code error;
        const auto status = std::filesystem::symlink_status(directory, error);
        if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status) ||
            !std::filesystem::is_empty(directory, error) || error) {
            std::fputs("Test fixture destination must be an existing empty directory\n", stderr);
            return 2;
        }
        auto rootKey = tls::MakeKey();
        auto root = tls::Certificate(rootKey.get(), 1, "gateway-process-fixture-root", nullptr, nullptr);
        tls::SaveCertificate(directory / "ca.crt", root.get());
        for (unsigned node = 1; node <= nodeCount; ++node) {
            auto key = tls::MakeKey();
            const std::string prefix = "node" + std::to_string(node);
            auto cert = tls::Certificate(key.get(), static_cast<long>(node + 1), prefix + ".mmo.internal",
                root.get(), rootKey.get());
            tls::SaveCertificate(directory / (prefix + ".crt"), cert.get());
            const auto keyPath = directory / (prefix + ".key");
            {
                tls::Bio out(BIO_new_file(keyPath.string().c_str(), "w"), BIO_free);
                tls::Require(out && PEM_write_bio_PrivateKey(out.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1);
            }
#ifndef _WIN32
            std::filesystem::permissions(keyPath, std::filesystem::perms::owner_read |
                std::filesystem::perms::owner_write, std::filesystem::perm_options::replace);
#endif
        }
        std::printf("PASS exported generated %u-node service test TLS fixture\n",nodeCount);
        return 0;
    } catch (...) {
        std::fputs("Gateway test certificate fixture export failed\n", stderr);
        return 1;
    }
}
