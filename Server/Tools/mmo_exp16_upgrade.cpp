// Schema16 step F: offline operator CLI for the explicit v15 -> v16 (EXP64) upgrade. See Exp16UpgradeCli.h.
#include "Exp16UpgradeCli.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
// Wide entry point: paths reach the tool as UTF-8 (the persistence layer's path encoding), not the ANSI code page.
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const auto u8 = std::filesystem::path(argv[i]).u8string();
        args.emplace_back(u8.begin(), u8.end());
    }
    return mmo::tools::exp16cli::RunExp16UpgradeCli(args, std::cout, std::cerr);
}
#else
int main(int argc, char** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    return mmo::tools::exp16cli::RunExp16UpgradeCli(args, std::cout, std::cerr);
}
#endif
