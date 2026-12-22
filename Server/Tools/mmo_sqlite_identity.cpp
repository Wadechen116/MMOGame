#include "SqliteIdentityCli.h"
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const auto text = std::filesystem::path(argv[i]).u8string();
        args.emplace_back(text.begin(), text.end());
    }
    return mmo::tools::identitycli::RunSqliteIdentityCli(args, std::cout, std::cerr);
}
#else
int main(int argc, char** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    return mmo::tools::identitycli::RunSqliteIdentityCli(args, std::cout, std::cerr);
}
#endif
