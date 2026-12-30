#pragma once
#include <cstdint>
#include <istream>
#include <string>
#include <vector>
namespace mmo::items::forge_parse {
// Tokenized non-empty lines ('#' comments stripped); lineNos gets source line numbers.
std::vector<std::vector<std::string>> Lines(std::istream& in, std::vector<int>& lineNos);
// Strict decimal (no sign, no spaces, no overflow, <= max).
bool U64(const std::string& s, uint64_t max, uint64_t& out);
}
