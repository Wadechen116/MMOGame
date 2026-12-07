#include "PersistenceService.h"

#include "SqliteGameStore.h"

#include <algorithm>
#include <cctype>

namespace mmo::persist {

namespace {
bool EqualsNoCase(const std::string& a, const std::string& b)
{
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}
} // namespace

Result<std::unique_ptr<PersistenceService>> PersistenceService::Start(const Config& cfg)
{
    std::unique_ptr<PersistenceService> svc(new PersistenceService(cfg));
    std::mutex openMu;
    std::condition_variable openCv;
    bool opened = false;
    Error openErr = Error::Ok;
    PersistenceService* raw = svc.get();
    svc->worker_ = std::thread([raw, &openMu, &openCv, &opened, &openErr] { raw->Run(openMu, openCv, opened, openErr); });
    std::unique_lock<std::mutex> lk(openMu);
    openCv.wait(lk, [&] { return opened; });
    if (openErr != Error::Ok) {
        lk.unlock();
        svc->worker_.join();  // worker exits after a failed open
        svc->worker_ = std::thread();
        return openErr;
    }
    return svc;
}

PersistenceService::~PersistenceService()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

PersistenceService::Request PersistenceService::MakeRequest(Reply::Kind kind, Ticket t, std::string a, std::string b)
{
    Request r;
    r.kind = kind;
    r.ticket = t;
    r.a = std::move(a);
    r.b = std::move(b);
    return r;
}

bool PersistenceService::Enqueue(Request r, bool client)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_) return false;
        if (!client) {
            // Coalesce: replace a still-queued save of the same character (keeps its FIFO position).
            for (auto& q : queue_) {
                if (r.kind == Reply::Kind::Save && q.kind == Reply::Kind::Save && q.rec.id == r.rec.id) {
                    q.rec = std::move(r.rec);
                    q.ticket = r.ticket;
                    return true;
                }
            }
        }
        const size_t limit = client ? cfg_.maxInflight - std::min(cfg_.saveReserve, cfg_.maxInflight) : cfg_.maxInflight;
        if (inflight_ >= limit) return false;
        ++inflight_;
        queue_.push_back(std::move(r));
    }
    cv_.notify_one();
    return true;
}

size_t PersistenceService::Inflight() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return inflight_;
}

bool PersistenceService::PostRegister(Ticket t, std::string username, std::string password)
{
    return Enqueue(MakeRequest(Reply::Kind::Register, t, std::move(username), std::move(password)), true);
}

bool PersistenceService::PostLogin(Ticket t, std::string username, std::string password)
{
    return Enqueue(MakeRequest(Reply::Kind::Login, t, std::move(username), std::move(password)), true);
}

bool PersistenceService::PostSelectOrCreate(Ticket t, AccountId account, std::string name, int32_t classId)
{
    Request r = MakeRequest(Reply::Kind::SelectOrCreate, t, std::move(name), {});
    r.account = account;
    r.classId = classId;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostSave(Ticket t, CharacterRecord rec)
{
    Request r = MakeRequest(Reply::Kind::Save, t, {}, {});
    r.rec = std::move(rec);
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostGuildCreate(Ticket t, CharacterRecord withCostPaid, int64_t cost, std::string guildName)
{
    Request r = MakeRequest(Reply::Kind::GuildCreate, t, std::move(guildName), {});
    r.rec = std::move(withCostPaid);
    r.amount = cost;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostGuildJoin(Ticket t, GuildId guild, CharacterId member, size_t maxMembers)
{
    Request r = MakeRequest(Reply::Kind::GuildJoin, t, {}, {});
    r.guild = guild;
    r.rec.id = member;
    r.maxMembers = maxMembers;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostGuildLeave(Ticket t, GuildId guild, CharacterId member)
{
    Request r = MakeRequest(Reply::Kind::GuildLeave, t, {}, {});
    r.guild = guild;
    r.rec.id = member;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostAddGold(Ticket t, CharacterId id, int64_t delta)
{
    Request r = MakeRequest(Reply::Kind::AddGold, t, {}, {});
    r.rec.id = id;
    r.amount = delta;
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostReload(Ticket t, CharacterId id)
{
    Request r = MakeRequest(Reply::Kind::Reload, t, {}, {});
    r.rec.id = id;
    return Enqueue(std::move(r), false);
}

void PersistenceService::Flush()
{
    std::unique_lock<std::mutex> lk(mu_);
    idleCv_.wait(lk, [&] { return queue_.empty() && !busy_; });
}

std::vector<Reply> PersistenceService::DrainReplies()
{
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<Reply> out;
    out.swap(replies_);
    inflight_ -= out.size();
    return out;
}

void PersistenceService::Run(std::mutex& openMu, std::condition_variable& openCv, bool& opened, Error& openErr)
{
    std::unique_ptr<IGameStore> store;
    Error err = Error::Io;
    try {
        if (cfg_.opener) {
            std::string message;  // backend detail; not propagated (Start reports an Error code only)
            store = cfg_.opener(message);
            err = store ? Error::Ok : Error::Io;
        } else {
            auto sq = SqliteGameStore::Open(cfg_.dbPath, cfg_.kdfIterations);
            err = sq.error();
            if (sq) store = std::move(sq.value());
        }
    } catch (...) {
        store.reset();
        err = Error::Io;
    }
    {
        std::lock_guard<std::mutex> lk(openMu);
        openErr = err;
        if (store) schemaVersion_ = store->SchemaVersion();
        opened = true;
        // Notify under the lock: Start() owns openCv on its stack and may destroy it as soon as it can lock.
        openCv.notify_all();
    }
    if (!store) return;
    IGameStore& db = *store;

    for (;;) {
        Request req;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;  // stop requested and fully drained
            req = std::move(queue_.front());
            queue_.pop_front();
            busy_ = true;
        }
        Reply rep;
        try {
            rep = Process(db, req);
        } catch (...) {
            rep = Reply();
            rep.kind = req.kind;
            rep.ticket = req.ticket;
            rep.error = Error::Io;
            rep.character.id = req.rec.id;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            replies_.push_back(std::move(rep));
            busy_ = false;
            if (queue_.empty()) idleCv_.notify_all();
        }
    }
}

void PersistenceService::LoadGuild(IGameStore& store, Reply& rep, GuildId g)
{
    auto loaded = store.LoadGuild(g);
    rep.guildExists = loaded.ok();
    // Only NotFound means absence; any other failure leaves the guild state unknown.
    if (!loaded && loaded.error() != Error::NotFound) rep.guildError = loaded.error();
    if (loaded) rep.guild = std::move(loaded.value());
}

void PersistenceService::LoadGuildOf(IGameStore& store, Reply& rep, CharacterId c)
{
    auto g = store.FindGuildByCharacter(c);
    if (!g) {
        if (g.error() != Error::NotInGuild) rep.guildError = g.error();  // unknown, not "no guild"
        return;
    }
    rep.guildId = g.value();
    LoadGuild(store, rep, rep.guildId);
}

Reply PersistenceService::Process(IGameStore& db, Request& r)
{
    Reply rep;
    rep.kind = r.kind;
    rep.ticket = r.ticket;
    switch (r.kind) {
    case Reply::Kind::Register: {
        auto res = db.CreateAccount(r.a, r.b);
        rep.error = res.error();
        if (res) rep.account = res.value();
        break;
    }
    case Reply::Kind::Login: {
        auto res = db.VerifyLogin(r.a, r.b);
        rep.error = res.error();
        if (res) rep.account = res.value();
        break;
    }
    case Reply::Kind::SelectOrCreate: {
        rep.account = r.account;
        auto list = db.ListCharacters(r.account);
        if (!list) { rep.error = list.error(); break; }
        CharacterId id = 0;
        for (const auto& c : list.value())
            if (EqualsNoCase(c.name, r.a)) { id = c.id; break; }
        if (id == 0) {
            auto created = db.CreateCharacter(r.account, r.a, r.classId);
            if (!created) { rep.error = created.error(); break; }
            id = created.value();
            rep.created = true;
        }
        auto loaded = db.LoadCharacter(id);
        rep.error = loaded.error();
        if (!loaded) break;
        rep.character = std::move(loaded.value());
        LoadGuildOf(db, rep, id);
        break;
    }
    case Reply::Kind::GuildCreate: {
        rep.character.id = r.rec.id;
        rep.character.name = r.rec.name;
        rep.goldDelta = r.amount;
        auto created = db.SaveCharacterAndCreateGuild(r.rec, r.a);  // atomic: both or neither
        rep.error = created.error();
        if (created) {
            rep.guildId = created.value();
            LoadGuild(db, rep, rep.guildId);
        }
        break;
    }
    case Reply::Kind::GuildJoin: {
        rep.character.id = r.rec.id;
        rep.guildId = r.guild;
        rep.error = db.AddGuildMember(r.guild, r.rec.id, r.maxMembers).error();
        LoadGuild(db, rep, r.guild);
        break;
    }
    case Reply::Kind::GuildLeave: {
        rep.character.id = r.rec.id;
        rep.guildId = r.guild;
        rep.error = db.RemoveGuildMember(r.guild, r.rec.id).error();
        LoadGuild(db, rep, r.guild);
        break;
    }
    case Reply::Kind::AddGold: {
        rep.character.id = r.rec.id;
        rep.goldDelta = r.amount;
        rep.error = db.AddGold(r.rec.id, r.amount).error();
        break;
    }
    case Reply::Kind::Reload: {
        auto loaded = db.LoadCharacter(r.rec.id);
        rep.error = loaded.error();
        if (loaded) rep.character = std::move(loaded.value());
        rep.character.id = r.rec.id;
        if (!loaded) break;
        // Guild membership is part of the authoritative state. A guild read failure fails the whole reload (the
        // caller retries) instead of reporting "not in a guild".
        auto g = db.FindGuildByCharacter(r.rec.id);
        if (!g) {
            if (g.error() != Error::NotInGuild) rep.error = g.error();
            break;
        }
        auto guild = db.LoadGuild(g.value());
        if (!guild) {
            if (guild.error() != Error::NotFound) rep.error = guild.error();  // NotFound: disbanded meanwhile
            break;
        }
        rep.guildId = g.value();
        rep.guildExists = true;
        rep.guild = std::move(guild.value());
        break;
    }
    case Reply::Kind::Save: {
        rep.error = db.SaveCharacter(r.rec).error();
        rep.character.id = r.rec.id;
        rep.character.name = r.rec.name;
        break;
    }
    }
    return rep;
}

} // namespace mmo::persist
