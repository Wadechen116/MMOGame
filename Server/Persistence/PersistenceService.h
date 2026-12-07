#pragma once
// PersistenceService: owns the game store (IGameStore: SQLite or PostgreSQL) on a dedicated worker thread.
// The game thread posts requests (never blocks on SQLite or the KDF) and drains replies once per tick.
// - One in-flight budget covers queued + processing + completed-but-undrained replies (maxInflight).
//   Client-originated requests (register/login/select) may only use maxInflight - saveReserve of it;
//   Post* returns false when over budget (caller answers "server busy").
// - Saves coalesce per character: a newer save replaces a still-queued save of the same character in place,
//   so the queue holds at most one save per character. PostSave returns false only when the whole budget is
//   used; the caller must keep that record and retry (saves are never silently dropped).
// - FIFO order: a save queued before a later select of the same character is applied first.
// - Worker exceptions are caught and reported as Error::Io; they never terminate the process.
// - Replies carry the caller's ticket; the caller drops replies whose session is gone.
#include "GameStore.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mmo::persist {

using Ticket = uint64_t;

struct Reply {
    enum class Kind { Register, Login, SelectOrCreate, Save, GuildCreate, GuildJoin, GuildLeave, AddGold, Reload };
    Kind kind = Kind::Save;
    Ticket ticket = 0;
    Error error = Error::Ok;
    AccountId account = 0;
    bool created = false;         // SelectOrCreate: true if a new character was created
    CharacterRecord character;    // SelectOrCreate result; Save/GuildCreate/AddGold: id/name of the character
    // SelectOrCreate (character's guild, if any) and Guild* replies (state after the operation):
    GuildId guildId = 0;          // guild the operation targeted / the character belongs to
    bool guildExists = false;     // false: no guild, or it was disbanded by the operation (valid only if guildError==Ok)
    // Ok: guildId/guildExists/guild are definitive. Any other value (e.g. Io): the guild state could not be read;
    // guildExists=false then means UNKNOWN, never "no guild".
    Error guildError = Error::Ok;
    GuildRecord guild;
    int64_t goldDelta = 0;        // GuildCreate: gold already deducted in the posted record (refund on failure)
};

class PersistenceService {
public:
    struct Config {
        std::string dbPath;
        uint32_t kdfIterations = 600000;
        size_t maxInflight = 4096;
        size_t saveReserve = 2048;  // part of maxInflight only saves may use
        // Optional backend opener, called on the worker thread (the store is used only there).
        // Empty: SqliteGameStore(dbPath, kdfIterations). Returning nullptr fails Start with Error::Io.
        std::function<std::unique_ptr<IGameStore>(std::string& error)> opener;
    };

    // Opens and migrates the store on the worker thread; returns the open error if any.
    static Result<std::unique_ptr<PersistenceService>> Start(const Config& cfg);
    // Completes every queued request (including saves), then stops the worker.
    ~PersistenceService();

    PersistenceService(const PersistenceService&) = delete;
    PersistenceService& operator=(const PersistenceService&) = delete;

    bool PostRegister(Ticket t, std::string username, std::string password);
    bool PostLogin(Ticket t, std::string username, std::string password);
    // Legacy protocol helper: the account's character with this name (case-insensitive) is loaded and never reset;
    // otherwise a new character is created (NameTaken if another account owns the name).
    bool PostSelectOrCreate(Ticket t, AccountId account, std::string name, int32_t classId);
    bool PostSave(Ticket t, CharacterRecord rec);
    // Guild operations (client-originated budget). GuildCreate saves `withCostPaid` (gold already deducted by
    // `cost`) and creates the guild in ONE transaction: both happen or neither.
    bool PostGuildCreate(Ticket t, CharacterRecord withCostPaid, int64_t cost, std::string guildName);
    bool PostGuildJoin(Ticket t, GuildId guild, CharacterId member, size_t maxMembers);
    bool PostGuildLeave(Ticket t, GuildId guild, CharacterId member);
    // Server-originated (save budget, never coalesced): gold += delta for an offline character (e.g. refund).
    bool PostAddGold(Ticket t, CharacterId id, int64_t delta);
    // Server-originated (save budget): loads the authoritative CharacterRecord by id (Reply::character) and its
    // guild (guildId/guildExists/guild), used to reconcile an online character whose state is stale or unknown
    // (StaleSnapshot, or an Io reply to an economic mutation). Any read failure, including the guild, fails it.
    bool PostReload(Ticket t, CharacterId id);
    size_t Inflight() const;

    // Blocks until all requests posted so far are processed (used at shutdown and in tests).
    void Flush();
    // Non-blocking: replies completed since the last call, in completion order.
    std::vector<Reply> DrainReplies();
    int SchemaVersion() const { return schemaVersion_; }

private:
    struct Request {
        Reply::Kind kind = Reply::Kind::Save;
        Ticket ticket = 0;
        std::string a, b;
        AccountId account = 0;
        int32_t classId = 0;
        CharacterRecord rec;
        GuildId guild = 0;
        int64_t amount = 0;
        size_t maxMembers = 0;
    };

    explicit PersistenceService(const Config& cfg) : cfg_(cfg) {}
    void Run(std::mutex& openMu, std::condition_variable& openCv, bool& opened, Error& openErr);
    Reply Process(IGameStore& store, Request& r);
    static void LoadGuild(IGameStore& store, Reply& rep, GuildId g);
    static void LoadGuildOf(IGameStore& store, Reply& rep, CharacterId c);
    bool Enqueue(Request r, bool bounded);
    static Request MakeRequest(Reply::Kind kind, Ticket t, std::string a, std::string b);

    Config cfg_;
    int schemaVersion_ = 0;
    std::thread worker_;
    mutable std::mutex mu_;
    std::condition_variable cv_;      // work available or stop
    std::condition_variable idleCv_;  // queue drained
    std::deque<Request> queue_;
    size_t inflight_ = 0;
    bool busy_ = false;
    bool stop_ = false;
    std::vector<Reply> replies_;
};

} // namespace mmo::persist
