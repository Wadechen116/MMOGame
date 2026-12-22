// Owner-side PG offline canonical15 identity session. See PgOfflineIdentity.h for the contract.
// Catalog inventory queries adapted from Codex's candidate canonical comparator
// (build-reports/pg-identity-tool-20261222/canonical/PgCanonical15.cpp), owner-reviewed.
#include "PgOfflineIdentity.h"

#include "Crypto.h"
#include "Exp16Migration.h"
#include "PgWorldStore.h"

#include <algorithm>
#include <cstring>
#include <regex>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

namespace mmo::persist::offline_identity {

using pg::Param;

const char* ToString(Outcome o)
{
    switch (o) {
    case Outcome::Committed: return "Committed(0)";
    case Outcome::Proceed: return "Proceed(1)";
    case Outcome::Already: return "Already(10)";
    case Outcome::Refused: return "Refused(50)";
    case Outcome::Unknown: return "Unknown(51)";
    case Outcome::Io: return "Io(52)";
    }
    return "?";
}

namespace {

constexpr const char* kNow = "(extract(epoch from clock_timestamp()) * 1000)::bigint";

const char* const kCatalogQueries[] = {
    "SELECT json_build_array('server',current_setting('server_version_num'))::text",
    "SELECT json_build_array('namespace',n.nspname,pg_get_userbyid(n.nspowner),n.nspacl::text)::text FROM pg_namespace n WHERE n.nspname=$1",
    "SELECT json_build_array('relation',c.relname,pg_get_userbyid(c.relowner),c.relkind,c.relpersistence,c.relrowsecurity,c.relforcerowsecurity,c.reloptions,c.relacl::text,c.relreplident,c.relispartition,pg_get_expr(c.relpartbound,c.oid))::text FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('column',c.relname,a.attnum,a.attname,format_type(a.atttypid,a.atttypmod),a.attnotnull,a.attidentity,a.attgenerated,a.attisdropped,pg_get_expr(d.adbin,d.adrelid),co.collname,cn.nspname,a.attacl::text)::text FROM pg_attribute a JOIN pg_class c ON c.oid=a.attrelid JOIN pg_namespace n ON n.oid=c.relnamespace LEFT JOIN pg_attrdef d ON d.adrelid=a.attrelid AND d.adnum=a.attnum LEFT JOIN pg_collation co ON co.oid=a.attcollation LEFT JOIN pg_namespace cn ON cn.oid=co.collnamespace WHERE n.nspname=$1 AND a.attnum>0",
    "SELECT json_build_array('constraint',c.relname,k.conname,k.contype,k.convalidated,k.condeferrable,k.condeferred,pg_get_constraintdef(k.oid,false))::text FROM pg_constraint k JOIN pg_namespace n ON n.oid=k.connamespace LEFT JOIN pg_class c ON c.oid=k.conrelid WHERE n.nspname=$1",
    "SELECT json_build_array('index',c.relname,i.indisvalid,i.indisready,i.indislive,pg_get_indexdef(i.indexrelid,0,false))::text FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('trigger',c.relname,CASE WHEN t.tgisinternal THEN k.conname ELSE t.tgname END,t.tgenabled,t.tgisinternal,t.tgtype,p.proname,pn.nspname,CASE WHEN t.tgisinternal THEN NULL ELSE pg_get_triggerdef(t.oid,false) END)::text FROM pg_trigger t JOIN pg_class c ON c.oid=t.tgrelid JOIN pg_namespace n ON n.oid=c.relnamespace LEFT JOIN pg_constraint k ON k.oid=t.tgconstraint JOIN pg_proc p ON p.oid=t.tgfoid JOIN pg_namespace pn ON pn.oid=p.pronamespace WHERE n.nspname=$1",
    "SELECT json_build_array('function',p.proname,pg_get_userbyid(p.proowner),pg_get_function_identity_arguments(p.oid),p.prokind,l.lanname,p.provolatile,p.proisstrict,p.prosecdef,p.proleakproof,p.proparallel,p.proconfig,p.proacl::text,CASE WHEN p.prokind IN ('f','p') THEN pg_get_functiondef(p.oid) ELSE p.prosrc END)::text FROM pg_proc p JOIN pg_namespace n ON n.oid=p.pronamespace JOIN pg_language l ON l.oid=p.prolang WHERE n.nspname=$1",
    "SELECT json_build_array('sequence',c.relname,format_type(s.seqtypid,NULL),s.seqstart,s.seqincrement,s.seqmax,s.seqmin,s.seqcache,s.seqcycle)::text FROM pg_sequence s JOIN pg_class c ON c.oid=s.seqrelid JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('rule',c.relname,r.rulename,pg_get_ruledef(r.oid,false))::text FROM pg_rewrite r JOIN pg_class c ON c.oid=r.ev_class JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('policy',c.relname,p.polname,p.polcmd,p.polpermissive,p.polroles::text,pg_get_expr(p.polqual,p.polrelid),pg_get_expr(p.polwithcheck,p.polrelid))::text FROM pg_policy p JOIN pg_class c ON c.oid=p.polrelid JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('type',t.typname,pg_get_userbyid(t.typowner),t.typtype,t.typcategory,t.typnotnull,format_type(t.typbasetype,t.typtypmod),t.typdefault,t.typacl::text)::text FROM pg_type t JOIN pg_namespace n ON n.oid=t.typnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('enum',t.typname,e.enumsortorder,e.enumlabel)::text FROM pg_enum e JOIN pg_type t ON t.oid=e.enumtypid JOIN pg_namespace n ON n.oid=t.typnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('sequence-owner',c.relname,d.deptype,rn.nspname,r.relname,a.attname)::text FROM pg_depend d JOIN pg_class c ON c.oid=d.objid JOIN pg_namespace n ON n.oid=c.relnamespace JOIN pg_class r ON r.oid=d.refobjid JOIN pg_namespace rn ON rn.oid=r.relnamespace JOIN pg_attribute a ON a.attrelid=r.oid AND a.attnum=d.refobjsubid WHERE n.nspname=$1 AND c.relkind='S' AND d.classid='pg_class'::regclass AND d.refclassid='pg_class'::regclass AND d.deptype IN ('a','i')",
    "SELECT json_build_array('inheritance',c.relname,pn.nspname,p.relname,i.inhseqno)::text FROM pg_inherits i JOIN pg_class c ON c.oid=i.inhrelid JOIN pg_namespace n ON n.oid=c.relnamespace JOIN pg_class p ON p.oid=i.inhparent JOIN pg_namespace pn ON pn.oid=p.relnamespace WHERE n.nspname=$1",
    "SELECT json_build_array('unsupported',(SELECT count(*) FROM pg_operator o WHERE o.oprnamespace=n.oid),(SELECT count(*) FROM pg_opclass o WHERE o.opcnamespace=n.oid),(SELECT count(*) FROM pg_opfamily o WHERE o.opfnamespace=n.oid),(SELECT count(*) FROM pg_collation o WHERE o.collnamespace=n.oid),(SELECT count(*) FROM pg_conversion o WHERE o.connamespace=n.oid),(SELECT count(*) FROM pg_extension o WHERE o.extnamespace=n.oid))::text FROM pg_namespace n WHERE n.nspname=$1",
};

bool CatalogInTx(pg::Conn& c, const std::string& schema, std::vector<std::string>& rows, std::string& error)
{
    rows.clear();
    if (!ValidPgSchemaName(schema) || !c.Healthy() || c.Idle() || c.InFailedTx()) {
        error = "catalog requires a healthy caller transaction";
        return false;
    }
    auto path = c.Exec("SELECT current_schemas(false)=ARRAY[$1]::name[]", {Param::T(schema)});
    if (!path.Ok() || path.Rows() != 1 || path.Text(0, 0) != "t") { error = "catalog search_path mismatch"; return false; }
    for (std::size_t i = 0; i < sizeof(kCatalogQueries) / sizeof(*kCatalogQueries); ++i) {
        auto r = i == 0 ? c.Exec(kCatalogQueries[i]) : c.Exec(kCatalogQueries[i], {Param::T(schema)});
        if (!r.Ok()) { rows.clear(); error = "catalog query failed"; return false; }
        if (rows.size() + static_cast<std::size_t>(r.Rows()) > 100000) { rows.clear(); error = "catalog too large"; return false; }
        for (int j = 0; j < r.Rows(); ++j) {
            if (r.IsNull(j, 0)) { rows.clear(); error = "catalog null row"; return false; }
            rows.push_back(r.Text(j, 0));
        }
    }
    std::sort(rows.begin(), rows.end());
    return true;
}

bool IsIdent(const std::string& s)
{
    static const std::regex re("^[a-z_][a-z0-9_]{0,62}$");
    return std::regex_match(s, re);
}

std::string RandomTag()
{
    const auto b = crypto::RandomBytes(16);
    return crypto::ToHex(b.data(), b.size());
}

// Rebuild a canonical strict spec from a parsed target (no free options can survive).
bool ParseStrict(const std::string& spec, PgTarget& out, std::string& why)
{
    if (!ParsePgTarget(spec, out, why)) return false;
    if (out.schemas.size() != 1 || !ValidPgSchemaName(out.schemas[0])) { why = "exactly one schema required"; return false; }
    if (!out.identity.legacy) { why = "identity= is not accepted in the spec (pass the trusted id separately)"; return false; }
    return true;
}

bool ReadBinding(pg::Conn& c, PgBinding& b)
{
    auto r = c.Exec("SELECT current_database(), host(inet_server_addr()), inet_server_port()");
    if (!r.Ok() || r.Rows() != 1 || r.IsNull(0, 1) || r.IsNull(0, 2)) return false;
    b = PgBinding{r.Text(0, 0), r.Text(0, 1), int(r.I(0, 2))};
    return true;
}

bool LockHeld(pg::Conn& c, int64_t key)
{
    auto r = c.Exec("SELECT count(*) FROM pg_locks WHERE locktype='advisory' AND pid=pg_backend_pid() AND granted "
                    "AND mode='ExclusiveLock' AND objsubid=1 "
                    "AND database=(SELECT oid FROM pg_database WHERE datname=current_database()) "
                    "AND classid::bigint=(($1::bigint>>32)&4294967295) AND objid::bigint=($1::bigint&4294967295)",
                    {Param::I(key)});
    return r.Ok() && r.Rows() == 1 && r.I(0, 0) == 1;
}

// Version, quiescence and character domain inside the caller's transaction. 0 ok, 50 refused, 52 io.
int DomainInTx(pg::Conn& c, const std::string& S, std::string& why)
{
    auto v = c.Exec("SELECT version FROM " + S + ".mmo_schema_version");
    if (!v.Ok()) { why = "version read"; return 52; }
    if (v.Rows() != 1 || v.IsNull(0, 0) || v.I(0, 0) != 15) { why = "schema version must be exactly one row = 15"; return 50; }
    auto busy = c.Exec("SELECT (SELECT count(*) FROM " + S + ".character_leases WHERE expires_db_ms > " + kNow +
                       "), (SELECT count(*) FROM " + S + ".transfer_tickets WHERE state = 1 OR (state = 0 AND expires_db_ms > " +
                       kNow + "))");
    if (!busy.Ok() || busy.Rows() != 1) { why = "quiescence query"; return 52; }
    if (busy.I(0, 0) != 0) { why = std::to_string(busy.I(0, 0)) + " active character lease(s)"; return 50; }
    if (busy.I(0, 1) != 0) { why = std::to_string(busy.I(0, 1)) + " transfer ticket(s) in flight"; return 50; }
    auto bounds = c.Exec("SELECT count(*) FROM " + S + ".characters WHERE id<=0 OR account_id<=0 OR class_id NOT BETWEEN 0 AND 15 "
                         "OR level<1 OR exp<0 OR gold<0 OR data_version<0 OR hp<0 OR mp<0 OR str<0 OR dex<0 OR intel<0 OR vit<0 "
                         "OR x IN ('NaN'::float8,'Infinity'::float8,'-Infinity'::float8) "
                         "OR y IN ('NaN'::float8,'Infinity'::float8,'-Infinity'::float8)");
    if (!bounds.Ok() || bounds.Rows() != 1) { why = "character domain query"; return 52; }
    if (bounds.I(0, 0) != 0) { why = "character domain mismatch"; return 50; }
    const auto oldC = Exp16Migration::BuildOldCurve(), newC = Exp16Migration::BuildNewCurve();
    int64_t after = 0;
    for (;;) {
        auto r = c.Exec("SELECT id, level, exp FROM " + S + ".characters WHERE id > $1 ORDER BY id LIMIT 1024", {Param::I(after)});
        if (!r.Ok()) { why = "character scan"; return 52; }
        if (r.Rows() == 0) break;
        for (int i = 0; i < r.Rows(); ++i) {
            Exp16Migration::Row row{r.I(i, 0), r.I(i, 1), r.I(i, 2)};
            if (row.id <= after || !Exp16Migration::PlanRow(row, oldC, newC)) { why = "legacy character progress mismatch"; return 50; }
            after = row.id;
        }
    }
    return 0;
}

}  // namespace

namespace testing {
bool ReadCatalogInTx(pg::Conn& c, const std::string& schema, std::vector<std::string>& rows, std::string& error)
{
    return CatalogInTx(c, schema, rows, error);
}
}  // namespace testing

// ======================================================================== artifact custody
#ifdef _WIN32
namespace {
std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), w.data(), n);
    return w;
}
bool FileId(HANDLE h, unsigned long& vol, uint64_t& idx, unsigned long& links)
{
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(h, &fi)) return false;
    vol = fi.dwVolumeSerialNumber;
    idx = (uint64_t(fi.nFileIndexHigh) << 32) | fi.nFileIndexLow;
    links = fi.nNumberOfLinks;
    return true;
}
}  // namespace

BackupArtifact::~BackupArtifact()
{
    if (h_) CloseHandle(static_cast<HANDLE>(h_));
}

std::unique_ptr<BackupArtifact> BackupArtifact::CreateNew(const std::string& absPath, std::string& error)
{
    std::wstring w = Widen(absPath);
    const bool absolute = w.size() > 3 && ((w[1] == L':' && (w[2] == L'\\' || w[2] == L'/')));
    if (!absolute || w.find(L"..") != std::wstring::npos) { error = "artifact path must be an absolute drive path without '..'"; return nullptr; }
    std::replace(w.begin(), w.end(), L'/', L'\\');
    const auto slash = w.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= w.size()) { error = "artifact path has no file name"; return nullptr; }
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = "artifact create-new failed (exists or not writable)"; return nullptr; }
    std::unique_ptr<BackupArtifact> a(new BackupArtifact());
    a->h_ = h;
    a->path_ = w;
    a->parent_ = w.substr(0, slash);
    unsigned long links = 0;
    if (!FileId(h, a->volume_, a->index_, links) || links != 1) { error = "artifact identity unavailable"; return nullptr; }
    return a;
}

bool BackupArtifact::Append(const void* data, std::size_t n)
{
    if (sealed_ || failed_ || !h_) return false;
    const char* p = static_cast<const char*>(data);
    while (n > 0) {
        const DWORD chunk = DWORD(std::min<std::size_t>(n, 1u << 20));
        DWORD wrote = 0;
        if (!WriteFile(static_cast<HANDLE>(h_), p, chunk, &wrote, nullptr) || wrote != chunk) { failed_ = true; return false; }
        p += chunk;
        n -= chunk;
    }
    return true;
}

bool BackupArtifact::Hash(std::string& hex, uint64_t& len, std::string& error)
{
    HANDLE h = static_cast<HANDLE>(h_);
    LARGE_INTEGER zero{}, size{};
    if (!GetFileSizeEx(h, &size) || !SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) { error = "artifact size/seek"; return false; }
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hh = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) { error = "sha256 provider"; return false; }
    bool ok = BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0) == 0;
    std::vector<unsigned char> buf(1u << 20);
    uint64_t total = 0;
    while (ok) {
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), DWORD(buf.size()), &got, nullptr)) { ok = false; break; }
        if (got == 0) break;
        total += got;
        ok = BCryptHashData(hh, buf.data(), got, 0) == 0;
    }
    unsigned char dig[32]{};
    if (ok) ok = BCryptFinishHash(hh, dig, sizeof dig, 0) == 0;
    if (hh) BCryptDestroyHash(hh);
    BCryptCloseAlgorithmProvider(alg, 0);
    LARGE_INTEGER end{};
    if (!ok || total != uint64_t(size.QuadPart) || !SetFilePointerEx(h, zero, &end, FILE_END)) { error = "artifact hash read"; return false; }
    hex = crypto::ToHex(dig, sizeof dig);
    len = total;
    return true;
}

bool BackupArtifact::Seal(std::string& error)
{
    if (sealed_ || failed_ || !h_) { error = "artifact not sealable"; return false; }
    if (!FlushFileBuffers(static_cast<HANDLE>(h_))) { error = "artifact flush failed"; failed_ = true; return false; }
    // Directory entry durability: flush the parent directory handle (NTFS journals the entry; a failed flush is
    // still fail-closed here).
    HANDLE d = CreateFileW(parent_.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (d == INVALID_HANDLE_VALUE) { error = "artifact parent directory open failed"; failed_ = true; return false; }
    const BOOL dflush = FlushFileBuffers(d);
    CloseHandle(d);
    if (!dflush) { error = "artifact parent directory flush failed"; failed_ = true; return false; }
    if (!Hash(sha_, len_, error) || len_ == 0) { if (error.empty()) error = "artifact is empty"; failed_ = true; return false; }
    sealed_ = true;
    return true;
}

bool BackupArtifact::Recheck(std::string& error)
{
    if (!sealed_ || failed_ || !h_) { error = "artifact not sealed"; return false; }
    HANDLE h = static_cast<HANDLE>(h_);
    unsigned long vol = 0, links = 0;
    uint64_t idx = 0;
    if (!FlushFileBuffers(h)) { error = "artifact flush failed"; return false; }
    if (!FileId(h, vol, idx, links) || vol != volume_ || idx != index_ || links != 1) { error = "artifact identity changed"; return false; }
    // The path must still name the held file (no rename/replace of the directory entry).
    HANDLE p = CreateFileW(path_.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (p == INVALID_HANDLE_VALUE) { error = "artifact path no longer resolves"; return false; }
    unsigned long pv = 0, pl = 0;
    uint64_t pi = 0;
    const bool same = FileId(p, pv, pi, pl) && pv == volume_ && pi == index_;
    CloseHandle(p);
    if (!same) { error = "artifact path resolves to another file"; return false; }
    std::string hex;
    uint64_t len = 0;
    if (!Hash(hex, len, error)) return false;
    if (len != len_ || hex != sha_) { error = "artifact length/digest changed"; return false; }
    return true;
}
#else
// POSIX custody (descriptor + link/path identity + owner policy) is not implemented/verified: fail closed.
BackupArtifact::~BackupArtifact() = default;
std::unique_ptr<BackupArtifact> BackupArtifact::CreateNew(const std::string&, std::string& error)
{
    error = "backup custody is only implemented on Windows (fail closed)";
    return nullptr;
}
bool BackupArtifact::Append(const void*, std::size_t) { return false; }
bool BackupArtifact::Hash(std::string&, uint64_t&, std::string& error) { error = "unsupported"; return false; }
bool BackupArtifact::Seal(std::string& error) { error = "unsupported"; return false; }
bool BackupArtifact::Recheck(std::string& error) { error = "unsupported"; return false; }
#endif

// ======================================================================== session
OfflineCanonical15IdentitySession::~OfflineCanonical15IdentitySession()
{
    // Closing the owned backend ends (rolls back) only this session's own open transaction and releases its locks.
    c_.reset();
    artifact_.reset();
}

void OfflineCanonical15IdentitySession::Lose()
{
    poisoned_ = true;
    state_ = State::Failed;
    c_.reset();  // disconnect: releases every session lock of THIS backend; never reconnect
}

bool OfflineCanonical15IdentitySession::Check(std::string& why)
{
    if (poisoned_ || !c_ || !c_->Healthy() || c_->BackendPid() != pid_) { why = "backend lost"; Lose(); return false; }
    std::string e;
    if (!VerifyBinding(*c_, target_, binding_, e)) { why = "binding changed: " + e; Lose(); return false; }
    for (int64_t k : {keys_[0], keys_[1], pg::kSchemaSerializerKey}) {
        if (!LockHeld(*c_, k)) { why = "advisory lock lost"; Lose(); return false; }
    }
    return true;
}

bool OfflineCanonical15IdentitySession::Owns(const std::string& tag, uint64_t gen, const void* owner) const
{
    return owner == this && !tag_.empty() && tag == tag_ && gen == gen_;
}

bool OfflineCanonical15IdentitySession::Fingerprint(pg::Conn& c, std::vector<std::string>& rows, std::string& why)
{
    rows.clear();
    const std::string& S = target_.schemas[0];
    auto rels = c.Exec("SELECT c.relname, c.relkind FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace "
                       "WHERE n.nspname=$1 AND c.relkind IN ('r','p','S') AND c.relname <> 'mmo_db_identity' ORDER BY c.relname",
                       {Param::T(S)});
    if (!rels.Ok()) { why = "fingerprint relation list"; return false; }
    for (int i = 0; i < rels.Rows(); ++i) {
        const std::string name = rels.Text(i, 0), kind = rels.Text(i, 1);
        if (!IsIdent(name)) { why = "unexpected relation name"; return false; }
        std::string sql = kind == "S"
            ? "SELECT 'seq " + name + " ' || last_value::text || ' ' || is_called::text FROM " + S + "." + name
            : "SELECT 'tab " + name + " ' || count(*)::text || ' ' || encode(sha256(convert_to(coalesce(string_agg(t::text, E'\\n' ORDER BY t::text), ''), 'UTF8')), 'hex') FROM " +
                  S + "." + name + " t";
        auto r = c.Exec(sql);
        if (!r.Ok() || r.Rows() != 1 || r.IsNull(0, 0)) { why = "fingerprint of " + name; return false; }
        rows.push_back(r.Text(0, 0));
    }
    return !rows.empty() || (why = "empty fingerprint", false);
}

std::unique_ptr<OfflineCanonical15IdentitySession> OfflineCanonical15IdentitySession::Open(
    const std::string& targetSpec, const std::string& trustedId, const std::string& referenceSpec, Outcome& outcome,
    std::string& detail)
{
    outcome = Outcome::Refused;
    detail.clear();
    std::unique_ptr<OfflineCanonical15IdentitySession> s(new OfflineCanonical15IdentitySession());
    PgTarget ref;
    if (!ValidDbInstanceId(trustedId)) { detail = "invalid trusted id"; return nullptr; }
    if (!ParseStrict(targetSpec, s->target_, detail)) return nullptr;
    if (!ParseStrict(referenceSpec, ref, detail)) return nullptr;
    if (ref.host != s->target_.host || ref.port != s->target_.port || ref.schemas != s->target_.schemas ||
        ref.user != s->target_.user || ref.dbname == s->target_.dbname || ref.dbname.rfind(kReferenceDbPrefix, 0) != 0) {
        detail = "reference must be a private mmo_identity_reference_* database on the same endpoint/schema/user";
        return nullptr;
    }
    s->trustedId_ = trustedId;
    try {
        s->tag_ = RandomTag();
    } catch (...) {
        outcome = Outcome::Io;
        detail = "random tag";
        return nullptr;
    }
    std::string e;
    s->c_ = pg::Conn::Open(BuildConninfo(s->target_), e);
    if (!s->c_ || !s->c_->Idle()) { outcome = Outcome::Io; detail = "connect: " + e; return nullptr; }
    s->pid_ = s->c_->BackendPid();
    if (!ReadBinding(*s->c_, s->binding_)) { outcome = Outcome::Io; detail = "endpoint read"; return nullptr; }
    if (!VerifyBinding(*s->c_, s->target_, s->binding_, e)) { detail = "binding: " + e; return nullptr; }
    int64_t k[2] = {deploy::PgDeployLockKey("legacy"), deploy::PgDeployLockKey(trustedId)};
    if (k[1] < k[0]) std::swap(k[0], k[1]);
    s->keys_[0] = k[0];
    s->keys_[1] = k[1];
    for (int64_t key : {k[0], k[1], pg::kSchemaSerializerKey}) {
        auto r = s->c_->Exec("SELECT pg_try_advisory_lock($1::bigint)", {Param::I(key)});
        if (!r.Ok() || r.Rows() != 1) { outcome = Outcome::Io; detail = "advisory lock query"; return nullptr; }
        if (r.Text(0, 0) != "t") { detail = "deployment/serializer lock held by another holder"; return nullptr; }
    }
    if (!s->Check(e)) { outcome = Outcome::Io; detail = e; return nullptr; }

    // Official references in the private reference database (never the target).
    auto rc = pg::Conn::Open(BuildConninfo(ref), e);
    if (!rc || !rc->Idle()) { outcome = Outcome::Io; detail = "reference connect: " + e; return nullptr; }
    PgBinding rb;
    if (!ReadBinding(*rc, rb) || rb.db != ref.dbname || rb.addr != s->binding_.addr || rb.port != s->binding_.port) {
        detail = "reference binding rejected";
        return nullptr;
    }
    const std::string& S = ref.schemas[0];
    auto empty = rc->Exec("SELECT count(*) FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname=$1",
                          {Param::T(S)});
    if (!empty.Ok() || empty.Rows() != 1 || empty.I(0, 0) != 0) { detail = "reference schema must be new and empty"; return nullptr; }
    if (!rc->Run("CREATE SCHEMA IF NOT EXISTS " + S) || !mmo::store::ApplyPgSchemaUpTo(*rc, 15, e)) {
        outcome = Outcome::Io;
        detail = "reference build: " + e;
        return nullptr;
    }
    auto readRef = [&](std::vector<std::string>& rows) {
        if (!rc->Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) return false;
        const bool ok = CatalogInTx(*rc, S, rows, e);
        return rc->Run("ROLLBACK") && ok;
    };
    if (!readRef(s->refA_) || !rc->Run("CREATE TABLE " + S + ".mmo_db_identity " + std::string(kCanonicalIdentityDefinition15)) ||
        !readRef(s->refB_) || s->refA_.empty() || s->refA_ == s->refB_) {
        outcome = Outcome::Io;
        detail = "reference catalog: " + e;
        return nullptr;
    }
    rc.reset();
    if (!s->Check(e)) { outcome = Outcome::Io; detail = e; return nullptr; }
    outcome = Outcome::Proceed;
    return s;
}

Outcome OfflineCanonical15IdentitySession::ProbeAndExport(std::unique_ptr<ExportToken>& token, std::string& detail)
{
    token.reset();
    detail.clear();
    if (state_ != State::Opened) { detail = "probe requires a freshly opened session"; return Outcome::Refused; }
    if (!Check(detail)) return Outcome::Io;
    const std::string& S = target_.schemas[0];
    auto end = [&](Outcome o, const std::string& why) {
        detail = why;
        if (c_ && !c_->Idle() && (!c_->Run("ROLLBACK") || !c_->Idle())) { Lose(); return Outcome::Io; }
        state_ = o == Outcome::Already ? State::Done : State::Failed;
        return o;
    };
    if (!c_->Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) return end(Outcome::Io, "begin");
    auto snap = c_->Exec("SELECT pg_export_snapshot()");
    if (!snap.Ok() || snap.Rows() != 1 || snap.IsNull(0, 0)) return end(Outcome::Io, "export snapshot");
    std::string why;
    std::vector<std::string> cat;
    if (!CatalogInTx(*c_, S, cat, why)) return end(Outcome::Io, why);
    if (cat == refA_) tableAbsent_ = true;
    else if (cat == refB_) tableAbsent_ = false;
    else return end(Outcome::Refused, "catalog is not canonical schema 15 (with or without the canonical identity table)");
    const int d = DomainInTx(*c_, S, why);
    if (d != 0) return end(d == 50 ? Outcome::Refused : Outcome::Io, why);
    if (!tableAbsent_) {
        auto r = c_->Exec("SELECT db_instance_id FROM " + S + ".mmo_db_identity");
        if (!r.Ok()) return end(Outcome::Io, "identity read");
        if (r.Rows() == 1) {
            if (r.Text(0, 0) != trustedId_) return end(Outcome::Refused, "database already has a different db_instance_id");
            if (!Check(why)) return Outcome::Io;
            return end(Outcome::Already, "same db_instance_id already present (validated; no backup)");
        }
        if (r.Rows() != 0) return end(Outcome::Refused, "identity table malformed");
    }
    if (!Fingerprint(*c_, fingerprint_, why)) return end(Outcome::Io, why);
    if (!Check(detail)) return Outcome::Io;
    ++gen_;
    token.reset(new ExportToken(this, tag_, gen_, snap.Text(0, 0)));
    state_ = State::Exported;
    detail = tableAbsent_ ? "canonical15 without identity table; backup required" : "canonical15 with empty identity table; backup required";
    return Outcome::Proceed;
}

BackupArtifact* OfflineCanonical15IdentitySession::CreateArtifact(const ExportToken& token, const std::string& absPath,
                                                                  std::string& detail)
{
    if (!Owns(token.tag_, token.gen_, token.owner_) || state_ != State::Exported || artifact_) {
        detail = "artifact requires this session's export token, once";
        return nullptr;
    }
    artifact_ = BackupArtifact::CreateNew(absPath, detail);
    return artifact_.get();
}

Outcome OfflineCanonical15IdentitySession::VerifyBackup(const ExportToken& token, const std::string& restoreSpec,
                                                        std::unique_ptr<VerifiedBackup>& out, std::string& detail)
{
    out.reset();
    detail.clear();
    if (!Owns(token.tag_, token.gen_, token.owner_) || state_ != State::Exported) { detail = "foreign or stale export token"; return Outcome::Refused; }
    if (!artifact_ || !artifact_->Sealed()) { detail = "no sealed artifact in custody"; return Outcome::Refused; }
    if (!artifact_->Recheck(detail)) return Outcome::Refused;
    if (!Check(detail)) return Outcome::Io;
    PgTarget rt;
    if (!ParseStrict(restoreSpec, rt, detail)) return Outcome::Refused;
    if (rt.host != target_.host || rt.port != target_.port || rt.schemas != target_.schemas || rt.user != target_.user ||
        rt.dbname == target_.dbname || rt.dbname.rfind(kRestoreDbPrefix, 0) != 0) {
        detail = "restore must be a private mmo_identity_restore_* database on the same endpoint/schema/user";
        return Outcome::Refused;
    }
    std::string e;
    auto rc = pg::Conn::Open(BuildConninfo(rt), e);
    if (!rc || !rc->Idle()) { detail = "restore connect: " + e; return Outcome::Io; }
    PgBinding rb;
    if (!ReadBinding(*rc, rb) || rb.db != rt.dbname || rb.addr != binding_.addr || rb.port != binding_.port) {
        detail = "restore binding rejected";
        return Outcome::Refused;
    }
    if (!rc->Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { detail = "restore begin"; return Outcome::Io; }
    std::vector<std::string> cat, fp;
    if (!CatalogInTx(*rc, rt.schemas[0], cat, e)) { detail = "restore catalog: " + e; return Outcome::Io; }
    if (cat != (tableAbsent_ ? refA_ : refB_)) { detail = "restored catalog differs from the source canonical shape"; return Outcome::Refused; }
    if (!tableAbsent_) {
        auto r = rc->Exec("SELECT count(*) FROM " + rt.schemas[0] + ".mmo_db_identity");
        if (!r.Ok() || r.Rows() != 1 || r.I(0, 0) != 0) { detail = "restored identity table not empty"; return Outcome::Refused; }
    }
    if (!Fingerprint(*rc, fp, e)) { detail = "restore fingerprint: " + e; return Outcome::Io; }
    rc->Run("ROLLBACK");
    rc.reset();
    if (fp != fingerprint_) { detail = "restored rows/sequences differ from the exported snapshot"; return Outcome::Refused; }
    if (!artifact_->Recheck(detail)) return Outcome::Refused;
    if (!Check(detail)) return Outcome::Io;
    out.reset(new VerifiedBackup(this, tag_, gen_, artifact_->Sha256Hex(), artifact_->Length()));
    state_ = State::Verified;
    return Outcome::Proceed;
}

Outcome OfflineCanonical15IdentitySession::CommitIdentity(const VerifiedBackup& ev, std::string& detail)
{
    detail.clear();
    if (!Owns(ev.tag_, ev.gen_, ev.owner_) || evidenceUsed_) { detail = "evidence not minted by this session (or already used)"; return Outcome::Refused; }
    if (state_ != State::Verified || !artifact_ || ev.sha_ != artifact_->Sha256Hex() || ev.len_ != artifact_->Length()) {
        detail = "session not in verified state";
        return Outcome::Refused;
    }
    evidenceUsed_ = true;
    std::string why;
    if (!artifact_->Recheck(why)) { state_ = State::Failed; detail = "backup custody: " + why; return Outcome::Refused; }
    if (!Check(detail)) return Outcome::Io;
    // End the export transaction; session EX keys + serializer stay on this backend.
    if (!c_->Run("ROLLBACK") || !c_->Idle() || !Check(detail)) { if (detail.empty()) detail = "export end"; Lose(); return Outcome::Io; }
    const std::string& S = target_.schemas[0];
    auto fail = [&](Outcome o, const std::string& w) {
        detail = w;
        state_ = State::Failed;
        if (c_ && !c_->Idle() && (!c_->Run("ROLLBACK") || !c_->Idle())) Lose();
        return o;
    };
    if (!c_->Run("BEGIN ISOLATION LEVEL REPEATABLE READ")) return fail(Outcome::Io, "begin");
    // Table locks FIRST (LOCK takes no snapshot); the snapshot is taken by the first query after them.
    std::string lock = "LOCK TABLE ";
    bool first = true;
    for (const auto& rel : PgExpectedRelations(15)) {  // official 15 inventory (excludes mmo_db_identity)
        if (rel == "mmo_db_identity") continue;
        lock += (first ? "" : ", ") + S + "." + rel;
        first = false;
    }
    if (!tableAbsent_) lock += ", " + S + ".mmo_db_identity";
    if (!c_->Run(lock + " IN EXCLUSIVE MODE")) return fail(Outcome::Io, "table locks");
    if (!Check(why)) return fail(Outcome::Io, why);
    std::vector<std::string> cat, fp;
    if (!CatalogInTx(*c_, S, cat, why)) return fail(Outcome::Io, why);
    if (cat != (tableAbsent_ ? refA_ : refB_)) return fail(Outcome::Refused, "source catalog changed since export");
    const int d = DomainInTx(*c_, S, why);
    if (d != 0) return fail(d == 50 ? Outcome::Refused : Outcome::Io, why);
    if (!Fingerprint(*c_, fp, why)) return fail(Outcome::Io, why);
    if (fp != fingerprint_) return fail(Outcome::Refused, "source rows/sequences changed since export");
    if (tableAbsent_) {
        if (!c_->Run("CREATE TABLE " + S + ".mmo_db_identity " + std::string(kCanonicalIdentityDefinition15)))
            return fail(Outcome::Io, "identity table create");
    } else {
        auto r = c_->Exec("SELECT count(*) FROM " + S + ".mmo_db_identity");
        if (!r.Ok() || r.Rows() != 1) return fail(Outcome::Io, "identity read");
        if (r.I(0, 0) != 0) return fail(Outcome::Refused, "identity appeared since export");
    }
    if (!CatalogInTx(*c_, S, cat, why)) return fail(Outcome::Io, why);
    if (cat != refB_) return fail(Outcome::Refused, "identity table does not match the canonical reference");
    auto ins = c_->Exec("INSERT INTO " + S + ".mmo_db_identity (k, db_instance_id, created_by) VALUES (1, $1, $2)",
                        {Param::T(trustedId_), Param::T(kIdentityCreatedBy)});
    if (!ins.Ok() || ins.Affected() != 1) return fail(Outcome::Io, "identity insert");
    auto back = c_->Exec("SELECT k, db_instance_id FROM " + S + ".mmo_db_identity");
    if (!back.Ok() || back.Rows() != 1 || back.I(0, 0) != 1 || back.Text(0, 1) != trustedId_) return fail(Outcome::Io, "identity reread");
    if (!CatalogInTx(*c_, S, cat, why) || cat != refB_) return fail(Outcome::Refused, "final catalog check");
    if (!artifact_->Recheck(why)) return fail(Outcome::Refused, "backup custody: " + why);
    if (!Check(why)) return fail(Outcome::Io, why);
    auto cr = c_->Exec("COMMIT");
    if (cr.Ok() && cr.CmdStatus() == "COMMIT") {
        state_ = State::Done;
        detail = tableAbsent_ ? "identity table created and row committed" : "identity row committed";
        return Outcome::Committed;
    }
    if (cr.Ok() && cr.CmdStatus() == "ROLLBACK") return fail(Outcome::Io, "COMMIT rolled back");
    state_ = State::Failed;
    detail = "COMMIT acknowledgement lost: outcome unknown; reconcile with the SAME id (reopen + probe)";
    Lose();
    return Outcome::Unknown;
}

}  // namespace mmo::persist::offline_identity
