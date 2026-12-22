// Party-PG lane: gameserver_party_award_tests on PostgreSQL. The SAME source as the SQLite suite
// (gameserver_party_award_tests.cpp) with its DB fixture switched to a private PG schema by MMO_PARTY_AWARD_PG.
// Usage: gameserver_party_award_pg_tests <e2e|retry|refuse> <scratch dir>; needs MMO_PG_CONNINFO, else exit 77.
#define MMO_PARTY_AWARD_PG 1
#include "gameserver_party_award_tests.cpp"
