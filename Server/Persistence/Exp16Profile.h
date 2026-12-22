#pragma once
// Schema16: the exact approved EXP16 profile (curve identity) and its pure validation. Header-only; shared by the
// explicit upgrade (PgExp16Upgrade.cpp, mmo_pg_capped) and the V16 store open (PgWorldStore.cpp, mmo_pg).
#include "Exp16Migration.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace mmo::store {

inline constexpr char kExp16OldCurveFnv64[] = "cd927b4a7a94a259";  // legacy reference capped, levels 1..100
inline constexpr char kExp16NewCurveFnv64[] = "2955800d4ccce413";  // 10*L^3, levels 1..1000

// FNV-1a 64 over the u64 little-endian thresholds, lowercase hex.
inline std::string Exp16CurveFnv64Hex(const ExperienceProgressionRules::Curve& curve)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (std::size_t level = 1; level <= curve.MaxLevel(); ++level) {
        const auto t = curve.ThresholdFor(level);
        if (!t) return "";
        for (int b = 0; b < 8; ++b) {
            h ^= (*t >> (8 * b)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016" PRIx64, h);
    return buf;
}

inline bool Exp16CurvesApproved(const ExperienceProgressionRules::Curve& oldCurve, const ExperienceProgressionRules::Curve& newCurve, std::string& why)
{
    if (!oldCurve || !newCurve) { why = "curve invalid"; return false; }
    // New: exactly 10*L^3 for L = 1..1000, computed here independently of the builder.
    if (newCurve.MaxLevel() != Exp16Migration::NewMaxLevel || newCurve.HasCappedThresholds()) { why = "new curve shape"; return false; }
    for (uint64_t L = 1; L <= Exp16Migration::NewMaxLevel; ++L)
        if (newCurve.ThresholdFor(std::size_t(L)) != std::optional<uint64_t>(10 * L * L * L)) { why = "new curve threshold"; return false; }
    // Old: legacy reference, 100 levels; L1..44 strictly increasing from 100 to 3731849658 (exact values pinned by
    // the digest), L45..100 = the historical uint32 cap.
    if (oldCurve.MaxLevel() != Exp16Migration::LegacyMaxLevel || !oldCurve.HasCappedThresholds()) { why = "old curve shape"; return false; }
    if (oldCurve.ThresholdFor(1) != std::optional<uint64_t>(100) || oldCurve.ThresholdFor(44) != std::optional<uint64_t>(3731849658ull)) {
        why = "old curve anchors";
        return false;
    }
    for (std::size_t L = 2; L <= 44; ++L)
        if (!(*oldCurve.ThresholdFor(L) > *oldCurve.ThresholdFor(L - 1))) { why = "old curve not increasing"; return false; }
    for (std::size_t L = 45; L <= 100; ++L)
        if (oldCurve.ThresholdFor(L) != std::optional<uint64_t>(ExperienceProgressionRules::LegacyExperienceCap)) { why = "old curve cap"; return false; }
    if (Exp16CurveFnv64Hex(oldCurve) != kExp16OldCurveFnv64) { why = "old curve digest"; return false; }
    if (Exp16CurveFnv64Hex(newCurve) != kExp16NewCurveFnv64) { why = "new curve digest"; return false; }
    return true;
}

inline bool Exp16UniqueIds(const std::vector<Exp16Migration::Row>& rows, int64_t& duplicateId)
{
    std::unordered_set<int64_t> seen;
    seen.reserve(rows.size());
    for (const auto& r : rows)
        if (!seen.insert(r.id).second) { duplicateId = r.id; return false; }
    return true;
}


// The mmo_exp_profile row as read from the database (all columns), validated against the exact approved profile.
struct Exp16ProfileRow {
    int64_t id = 0, curveVersion = 0, oldMaxLevel = 0, newMaxLevel = 0, fromSchema = 0, migratedRows = -1, migratedDbMs = 0;
    std::string oldCurve, oldCurveFnv64, newCurve, newCurveFnv64, backupEvidence;
};
inline bool Exp16ProfileRowApproved(const Exp16ProfileRow& r, std::string& why)
{
    const auto oldC = Exp16Migration::BuildOldCurve();
    const auto newC = Exp16Migration::BuildNewCurve();
    if (!Exp16CurvesApproved(oldC, newC, why)) return false;
    if (r.id != 1 || r.curveVersion != 16) { why = "profile id / curve_version"; return false; }
    if (r.oldCurve != "legacy-reference-capped-u32" || r.oldMaxLevel != 100 || r.oldCurveFnv64 != Exp16CurveFnv64Hex(oldC)) {
        why = "profile old curve";
        return false;
    }
    if (r.newCurve != "cubic-10L3" || r.newMaxLevel != 1000 || r.newCurveFnv64 != Exp16CurveFnv64Hex(newC)) {
        why = "profile new curve";
        return false;
    }
    if (r.fromSchema != 15 || r.migratedRows < 0 || r.backupEvidence != "pg-operator-confirmed" || r.migratedDbMs <= 0) {
        why = "profile provenance";
        return false;
    }
    return true;
}

}  // namespace mmo::store
