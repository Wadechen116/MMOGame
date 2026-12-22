#pragma once
// Explicit offline provisioning of a trusted identity on an existing schema15 database.
// This command neither creates/migrates a database nor changes an existing different identity.
// Every real write requires operator confirmation, a held exclusive deployment lock,
// no active authority, canonical identity metadata, and a durable verified backup.
#include <iosfwd>
#include <string>
#include <vector>

namespace mmo::tools::identitycli {

enum ExitCode : int {
    kExitOk = 0,
    kExitUsage = 2,
    kExitLockBusy = 3,
    kExitBackupFailed = 4,
    kExitAlready = 10,
    kExitRefusedInFlight = 20,
    kExitCommittedCleanupFailed = 30,
    kExitUnknown = 40,
    kExitNotChanged = 50,
};

int RunSqliteIdentityCli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

}  // namespace mmo::tools::identitycli
