#pragma once
// R-07 L2: PersistenceService has no raw SqliteGameStore fallback any more; tests that used the empty-opener default
// now start through the production factory route (store::OpenGameStore: OpenCappedAcquire(Legacy15) + FromCapped).
#include "PersistenceService.h"
#include "StoreFactory.h"

#include <string>

inline mmo::persist::PersistenceService::Config WithFactoryOpener(mmo::persist::PersistenceService::Config c)
{
    const std::string path = c.dbPath;
    const uint32_t kdf = c.kdfIterations;
    c.opener = [path, kdf](std::string& error) { return mmo::store::OpenGameStore(path, kdf, error); };
    return c;
}
