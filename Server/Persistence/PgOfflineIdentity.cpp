// Owner-side PG offline canonical15 identity session. See PgOfflineIdentity.h for the contract.
// Catalog inventory queries adapted from Codex's candidate canonical comparator
// (build-reports/pg-identity-tool-20261222/canonical/PgCanonical15.cpp), owner-reviewed.
#include "PgOfflineIdentity.h"

#include "Crypto.h"
#include "Exp16Migration.h"
#include "PgWorldStore.h"
#include "PgDeadlineWatchdog.h"

#include <algorithm>
#include <cstring>
#include <regex>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <new>
#include <thread>
#include <cwchar>
#include <cwctype>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")
#endif

namespace mmo::persist::offline_identity {

using pg::Param;

#ifdef MMO_PGID_TEST_HOOKS
namespace testing {
namespace {
AckLoss g_ackLoss = AckLoss::None;
std::string g_substitute;
std::function<void(const std::string&)> g_hooks[4];
bool g_createAckLoss = false;
CancelPoint g_cancelFail = CancelPoint::None;
std::atomic<int> g_throw{0};
std::function<void()> g_beforeThrow;
void RunRestoreHook(RestorePoint p, const std::string& db)
{
    auto fn = std::move(g_hooks[int(p)]);
    g_hooks[int(p)] = nullptr;
    if (fn) fn(db);
}
std::atomic<int> g_commitThrow{0};
void MaybeCommitThrow(CommitThrowPoint p)
{
    int expected = int(p);
    if (g_commitThrow.compare_exchange_strong(expected, 0)) throw std::bad_alloc();
}
void MaybeThrow(ThrowPoint p)
{
    int expected = int(p);
    if (g_throw.compare_exchange_strong(expected, 0)) {
        auto before = std::move(g_beforeThrow);
        g_beforeThrow = nullptr;
        if (before) before();
        throw std::bad_alloc();
    }
}
}  // namespace
void SetCommitAckLoss(AckLoss mode) { g_ackLoss = mode; }
void SetRestoreStreamSubstitute(const std::string& path) { g_substitute = path; }
void SetRestoreHook(RestorePoint point, std::function<void(const std::string&)> fn) { g_hooks[int(point)] = std::move(fn); }
void SetCreateAckLoss(bool on) { g_createAckLoss = on; }
void SetCancelFail(CancelPoint point) { g_cancelFail = point; }
void SetCommitThrow(CommitThrowPoint point) { g_commitThrow = int(point); }
void SetRestoreThrow(ThrowPoint point, std::function<void()> before)
{
    g_beforeThrow = std::move(before);
    g_throw = int(point);
}
}  // namespace testing
#endif

const char* ToString(ScratchCleanup c)
{
    switch (c) {
    case ScratchCleanup::None: return "None";
    case ScratchCleanup::Dropped: return "Dropped";
    case ScratchCleanup::NotDropped: return "NotDropped";
    case ScratchCleanup::IdentityChanged: return "IdentityChanged";
    case ScratchCleanup::PossibleLeftover: return "PossibleLeftover";
    }
    return "?";
}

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
bool SameText(const std::wstring& a, const std::wstring& b)
{
    return a.size() == b.size() &&
           CompareStringOrdinal(a.data(), int(a.size()), b.data(), int(b.size()), TRUE) == CSTR_EQUAL;
}
// Normalized DOS final path of an open handle ("C:\..."); false for UNC / unexpected forms.
bool FinalPath(HANDLE h, std::wstring& out)
{
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= buf.size()) return false;
    out.assign(buf.data(), n);
    if (out.rfind(L"\\\\?\\UNC\\", 0) == 0) return false;
    if (out.rfind(L"\\\\?\\", 0) == 0) out.erase(0, 4);
    return out.size() >= 3 && out[1] == L':' && out[2] == L'\\';
}
bool IsPlainDir(HANDLE h)
{
    FILE_ATTRIBUTE_TAG_INFO t{};
    return GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof t) && (t.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           !(t.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
}
struct Sid {
    unsigned char b[SECURITY_MAX_SID_SIZE]{};
    bool Make(WELL_KNOWN_SID_TYPE t)
    {
        DWORD n = sizeof b;
        return CreateWellKnownSid(t, nullptr, b, &n) != 0;
    }
    PSID p() { return b; }
};
// Trusted-directory policy on the held parent handle: owner and DACL.
bool TrustedDirectory(HANDLE dir, std::string& why)
{
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(dir, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl,
                        nullptr, &sd) != ERROR_SUCCESS) {
        why = "artifact parent security descriptor unreadable";
        return false;
    }
    struct Free { PSECURITY_DESCRIPTOR p; ~Free() { if (p) LocalFree(p); } } freeSd{sd};
    // Current user SID.
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) { why = "process token"; return false; }
    std::vector<unsigned char> tu(512);
    DWORD need = 0;
    const BOOL got = GetTokenInformation(tok, TokenUser, tu.data(), DWORD(tu.size()), &need);
    CloseHandle(tok);
    if (!got) { why = "process token user"; return false; }
    const PSID me = reinterpret_cast<TOKEN_USER*>(tu.data())->User.Sid;
    Sid admins, system;
    if (!admins.Make(WinBuiltinAdministratorsSid) || !system.Make(WinLocalSystemSid)) { why = "well-known sid"; return false; }
    if (!owner || !(EqualSid(owner, me) || EqualSid(owner, admins.p()) || EqualSid(owner, system.p()))) {
        why = "artifact parent directory owner is not the current user, Administrators or SYSTEM";
        return false;
    }
    if (!dacl) { why = "artifact parent directory has a NULL DACL (everyone full access)"; return false; }
    const WELL_KNOWN_SID_TYPE broadTypes[] = {WinWorldSid, WinAuthenticatedUserSid, WinBuiltinUsersSid,
                                              WinInteractiveSid, WinAnonymousSid, WinBuiltinGuestsSid};
    std::vector<Sid> broad(sizeof broadTypes / sizeof *broadTypes);
    for (std::size_t i = 0; i < broad.size(); ++i)
        if (!broad[i].Make(broadTypes[i])) { why = "well-known sid"; return false; }
    const ACCESS_MASK writeBits = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_DELETE_CHILD | FILE_WRITE_EA |
                                  FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* ace = nullptr;
        if (!GetAce(dacl, i, &ace)) { why = "artifact parent ACE unreadable"; return false; }
        const auto* hd = static_cast<ACE_HEADER*>(ace);
        if (hd->AceType == ACCESS_DENIED_ACE_TYPE || hd->AceType == SYSTEM_AUDIT_ACE_TYPE) continue;
        if (hd->AceType != ACCESS_ALLOWED_ACE_TYPE) { why = "artifact parent DACL has an unsupported allow ACE type"; return false; }
        const auto* a = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        const PSID sid = const_cast<DWORD*>(&a->SidStart);
        if (!(a->Mask & writeBits)) continue;
        for (auto& b : broad)
            if (EqualSid(sid, b.p())) { why = "artifact parent directory grants write/delete to a broad principal"; return false; }
    }
    return true;
}
// Open the parent under the trusted-directory policy and RETAIN it (no FILE_SHARE_DELETE).
HANDLE OpenTrustedParent(const std::wstring& parent, std::wstring& finalParent, std::string& why)
{
    const std::wstring root = parent.substr(0, 3);
    if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) { why = "artifact parent must be on a fixed local volume"; return INVALID_HANDLE_VALUE; }
    // Every component (root excluded) must be a plain directory, not a reparse point.
    for (std::size_t pos = 3; pos <= parent.size(); ++pos) {
        if (pos != parent.size() && parent[pos] != L'\\') continue;
        const std::wstring comp = parent.substr(0, pos);
        HANDLE c = CreateFileW(comp.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (c == INVALID_HANDLE_VALUE) { why = "artifact parent component cannot be opened"; return INVALID_HANDLE_VALUE; }
        const bool plain = IsPlainDir(c);
        CloseHandle(c);
        if (!plain) { why = "artifact parent component is not a plain directory (reparse point / junction / link)"; return INVALID_HANDLE_VALUE; }
    }
    HANDLE d = CreateFileW(parent.c_str(), GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (d == INVALID_HANDLE_VALUE) { why = "artifact parent directory open (no delete sharing) failed"; return INVALID_HANDLE_VALUE; }
    if (!IsPlainDir(d)) { CloseHandle(d); why = "artifact parent is not a plain directory"; return INVALID_HANDLE_VALUE; }
    if (!FinalPath(d, finalParent) || !SameText(finalParent, parent)) {
        CloseHandle(d);
        why = "artifact parent final path differs from the requested path (alias / junction / short name)";
        return INVALID_HANDLE_VALUE;
    }
    if (!TrustedDirectory(d, why)) { CloseHandle(d); return INVALID_HANDLE_VALUE; }
    return d;
}
}  // namespace

BackupArtifact::~BackupArtifact()
{
    if (h_) CloseHandle(static_cast<HANDLE>(h_));
    if (dir_) CloseHandle(static_cast<HANDLE>(dir_));
}

std::unique_ptr<BackupArtifact> BackupArtifact::CreateNew(const std::string& absPath, std::string& error)
{
    std::wstring w = Widen(absPath);
    const bool absolute = w.size() > 3 && ((w[1] == L':' && (w[2] == L'\\' || w[2] == L'/')));
    if (!absolute || w.find(L"..") != std::wstring::npos) { error = "artifact path must be an absolute drive path without '..'"; return nullptr; }
    std::replace(w.begin(), w.end(), L'/', L'\\');
    if (w.find(L"\\\\") != std::wstring::npos || w.find(L'~') != std::wstring::npos || w.find(L':', 2) != std::wstring::npos) {
        error = "artifact path must not contain empty components, short names or streams";
        return nullptr;
    }
    const auto slash = w.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash < 3 || slash + 1 >= w.size()) { error = "artifact path needs a non-root parent and a file name"; return nullptr; }
    std::unique_ptr<BackupArtifact> a(new BackupArtifact());
    a->path_ = w;
    a->parent_ = w.substr(0, slash);
    HANDLE d = OpenTrustedParent(a->parent_, a->finalParent_, error);
    if (d == INVALID_HANDLE_VALUE) return nullptr;
    a->dir_ = d;
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = "artifact create-new failed (exists or not writable)"; return nullptr; }
    a->h_ = h;
    unsigned long links = 0;
    if (!FileId(h, a->volume_, a->index_, links) || links != 1) { error = "artifact identity unavailable"; return nullptr; }
    // The created file must sit in THE held parent (an ancestor swapped between the parent open and the create would
    // place it elsewhere).
    std::wstring fparent;
    if (!FinalPath(h, a->finalPath_) || !FinalPath(d, fparent) || !SameText(fparent, a->finalParent_) ||
        !SameText(a->finalPath_, a->finalParent_ + L"\\" + w.substr(slash + 1))) {
        error = "artifact was not created inside the held parent directory";
        return nullptr;
    }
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

bool BackupArtifact::Hash(std::string& hex, uint64_t& len, std::string& error, void* sink)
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
    bool sinkOk = true;
    while (ok) {
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), DWORD(buf.size()), &got, nullptr)) { ok = false; break; }
        if (got == 0) break;
        total += got;
        ok = BCryptHashData(hh, buf.data(), got, 0) == 0;
#ifdef MMO_PGID_TEST_HOOKS
        if (sink) testing::MaybeThrow(testing::ThrowPoint::InStream);
#endif
        if (ok && sink) {
            DWORD off = 0;
            while (off < got) {
                DWORD w = 0;
                if (!WriteFile(static_cast<HANDLE>(sink), buf.data() + off, got - off, &w, nullptr) || w == 0) { sinkOk = false; break; }
                off += w;
            }
            if (!sinkOk) { ok = false; break; }
        }
    }
    unsigned char dig[32]{};
    if (ok) ok = BCryptFinishHash(hh, dig, sizeof dig, 0) == 0;
    if (hh) BCryptDestroyHash(hh);
    BCryptCloseAlgorithmProvider(alg, 0);
    LARGE_INTEGER end{};
    if (!ok || total != uint64_t(size.QuadPart) || !SetFilePointerEx(h, zero, &end, FILE_END)) {
        error = sinkOk ? "artifact hash read" : "restore tool stopped reading the artifact stream";
        return false;
    }
    hex = crypto::ToHex(dig, sizeof dig);
    len = total;
    return true;
}

bool BackupArtifact::Seal(std::string& error)
{
    if (sealed_ || failed_ || !h_ || !dir_) { error = "artifact not sealable"; return false; }
    if (!FlushFileBuffers(static_cast<HANDLE>(h_))) { error = "artifact flush failed"; failed_ = true; return false; }
    // Directory entry durability: flush THE RETAINED parent handle (it stays open after Seal).
    if (!FlushFileBuffers(static_cast<HANDLE>(dir_))) { error = "artifact parent directory flush failed"; failed_ = true; return false; }
    if (!Hash(sha_, len_, error) || len_ == 0) { if (error.empty()) error = "artifact is empty"; failed_ = true; return false; }
    sealed_ = true;
    return true;
}

bool BackupArtifact::Recheck(std::string& error)
{
    if (!sealed_ || failed_ || !h_ || !dir_) { error = "artifact not sealed"; return false; }
    HANDLE h = static_cast<HANDLE>(h_);
    unsigned long vol = 0, links = 0;
    uint64_t idx = 0;
    if (!FlushFileBuffers(h)) { error = "artifact flush failed"; return false; }
    if (!FileId(h, vol, idx, links) || vol != volume_ || idx != index_ || links != 1) { error = "artifact identity changed"; return false; }
    // Retained parent: still a plain directory at the same final path; the file still at parent + name.
    std::wstring fparent, fpath;
    if (!IsPlainDir(static_cast<HANDLE>(dir_)) || !FinalPath(static_cast<HANDLE>(dir_), fparent) || !SameText(fparent, finalParent_)) {
        error = "artifact parent directory moved or changed";
        return false;
    }
    if (!FinalPath(h, fpath) || !SameText(fpath, finalPath_)) { error = "artifact final path changed"; return false; }
    // The path must still name the held file (no rename/replace of the directory entry).
    HANDLE p = CreateFileW(path_.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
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
bool BackupArtifact::Hash(std::string&, uint64_t&, std::string& error, void*) { error = "unsupported"; return false; }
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
    // Private reference database: lift the operator 5 s statement timeout for the official migration build.
    if (!rc->Run("SET statement_timeout = 0") || !rc->Run("CREATE SCHEMA IF NOT EXISTS " + S) || !mmo::store::ApplyPgSchemaUpTo(*rc, 15, e)) {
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

Outcome OfflineCanonical15IdentitySession::CompareRestored(pg::Conn& rc, std::string& detail)
{
    const std::string& S = target_.schemas[0];
    std::string e;
    if (!rc.Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { detail = "restore begin"; return Outcome::Io; }
    auto end = [&](Outcome o, const std::string& why) {
        detail = why;
        rc.Run("ROLLBACK");
        return o;
    };
    auto ns = rc.Exec("SELECT count(*) FROM pg_namespace WHERE nspname=$1", {Param::T(S)});
    if (!ns.Ok() || ns.Rows() != 1) return end(Outcome::Io, "restore namespace read");
    if (ns.I(0, 0) != 1) return end(Outcome::Refused, "restored database lacks the source schema");
    std::vector<std::string> cat, fp;
    if (!CatalogInTx(rc, S, cat, e)) return end(Outcome::Io, "restore catalog: " + e);
    if (cat != (tableAbsent_ ? refA_ : refB_)) return end(Outcome::Refused, "restored catalog differs from the source canonical shape");
    if (!tableAbsent_) {
        auto r = rc.Exec("SELECT count(*) FROM " + S + ".mmo_db_identity");
        if (!r.Ok() || r.Rows() != 1 || r.I(0, 0) != 0) return end(Outcome::Refused, "restored identity table not empty");
    }
    if (!Fingerprint(rc, fp, e)) return end(Outcome::Io, "restore fingerprint: " + e);
    if (fp != fingerprint_) return end(Outcome::Refused, "restored rows/sequences differ from the exported snapshot");
    return end(Outcome::Proceed, "");
}

Outcome OfflineCanonical15IdentitySession::DiagnoseCallerRestore(const ExportToken& token, const std::string& restoreSpec,
                                                                 std::string& detail)
{
    detail.clear();
    if (!Owns(token.tag_, token.gen_, token.owner_) || state_ != State::Exported) { detail = "foreign or stale export token"; return Outcome::Refused; }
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
    const Outcome o = CompareRestored(*rc, detail);
    if (o == Outcome::Proceed) detail = "DIAGNOSTIC: caller restore matches the snapshot (no evidence minted; not write authorization)";
    return o;
}

namespace {
// Conninfo for the session's OWN maintenance / scratch connections: same endpoint and user. No server-side
// statement/lock timeout here: RestoreAndVerify bounds its statements with its own deadline watchdog (PQcancel), and
// the scratch cleanup sets its own fixed statement_timeout / lock_timeout. connect_timeout is bounded by the caller.
std::string OwnConninfo(const PgTarget& t, const std::string& db, bool withSchema, long long connectSecs = 10)
{
    if (connectSecs < 2) connectSecs = 2;  // libpq minimum
    if (connectSecs > 10) connectSecs = 10;
    std::string s = "host='" + t.host + "' port='" + std::to_string(t.port) + "' dbname='" + db + "'" +
                    (t.user ? " user='" + *t.user + "'" : std::string()) + " connect_timeout='" + std::to_string(connectSecs) + "'";
    if (withSchema) s += " options='-csearch_path=" + t.schemas[0] + "'";
    return s;
}
#ifdef _WIN32
// MSVCRT argv quoting.
std::wstring QuoteArg(const std::wstring& a)
{
    std::wstring o = L"\"";
    std::size_t bs = 0;
    for (wchar_t ch : a) {
        if (ch == L'\\') { ++bs; continue; }
        if (ch == L'"') { o.append(bs * 2 + 1, L'\\'); bs = 0; o += ch; continue; }
        o.append(bs, L'\\');
        bs = 0;
        o += ch;
    }
    o.append(bs * 2, L'\\');
    return o + L"\"";
}
// Current environment without libpq routing variables (PGHOST, PGSERVICE, PGOPTIONS, ...); the explicit conninfo
// then fully determines the endpoint. Password sources (PGPASSWORD, PGPASSFILE) are deliberately kept.
std::vector<wchar_t> ScrubbedEnvironment()
{
    std::vector<wchar_t> out;
    wchar_t* env = GetEnvironmentStringsW();
    if (env) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
            std::wstring v(p);
            std::wstring up = v.substr(0, v.find(L'='));
            for (auto& ch : up) ch = wchar_t(towupper(ch));
            if (up.rfind(L"PG", 0) == 0 && up != L"PGPASSWORD" && up != L"PGPASSFILE") continue;
            out.insert(out.end(), v.begin(), v.end());
            out.push_back(L'\0');
        }
        FreeEnvironmentStringsW(env);
    }
    out.push_back(L'\0');
    if (out.size() == 1) out.push_back(L'\0');
    return out;
}

using Clock = std::chrono::steady_clock;

// Owned Win32 handle (closed on every exit path).
struct HandleGuard {
    HANDLE h = nullptr;
    HandleGuard() = default;
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    ~HandleGuard() { Close(); }
    void Close() noexcept
    {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = nullptr;
    }
};

// Deadline watchdog (PgDeadlineWatchdog.h): job kill + connection cancels at the deadline; cancels run with its mutex
// released, handles shared-owned so none is freed during an in-flight cancel. Never throws out of its thread.
void TerminateJobCb(void* j) { TerminateJobObject(static_cast<HANDLE>(j), 1); }
struct Watchdog : detail::BasicWatchdog<pg::CancelHandle> {
    explicit Watchdog(Clock::time_point deadline) : BasicWatchdog(deadline, &TerminateJobCb) {}
    void AttachJob(HANDLE j) noexcept { BasicWatchdog::AttachJob(static_cast<void*>(j)); }
};

// Connection cancel registration with the watchdog (removed before the connection is closed). These connections have
// no server-side statement/lock timeout, so the registered cancel handle is the ONLY deadline mechanism: callers must
// check Ok() and fail closed (issue no SQL on the connection) when the handle could not be obtained.
struct CancelReg {
    Watchdog* wd = nullptr;
    std::shared_ptr<pg::CancelHandle> h;  // shared with an in-flight watchdog cancel
    CancelReg(Watchdog& w, pg::Conn& c, int which) : wd(&w), h(c.MakeCancel())
    {
#ifdef MMO_PGID_TEST_HOOKS
        if (which != 0 && int(testing::g_cancelFail) == which) {
            testing::g_cancelFail = testing::CancelPoint::None;
            h.reset();
        }
#else
        (void)which;
#endif
        if (h) wd->Add(h);
    }
    bool Ok() const { return h != nullptr; }
    ~CancelReg() { if (h) wd->Remove(h.get()); }
    CancelReg(const CancelReg&) = delete;
    CancelReg& operator=(const CancelReg&) = delete;
};

// Job object owning the pg_restore process tree: KILL_ON_JOB_CLOSE plus an explicit terminate on every exit path.
struct JobGuard {
    HANDLE h = nullptr;
    Watchdog* wd = nullptr;
    JobGuard() = default;
    JobGuard(const JobGuard&) = delete;
    JobGuard& operator=(const JobGuard&) = delete;
    void Kill() noexcept { if (h) TerminateJobObject(h, 1); }
    ~JobGuard()
    {
        if (wd) wd->AttachJob(nullptr);
        Kill();
        if (h) CloseHandle(h);
    }
};

// A std::thread that is never destroyed joinable: the destructor (every exit path, including exceptions) kills the
// job, cancels the thread's synchronous I/O until it ends, then joins.
struct ThreadGuard {
    std::thread t;
    HANDLE job = nullptr;
    ThreadGuard() = default;
    ThreadGuard(const ThreadGuard&) = delete;
    ThreadGuard& operator=(const ThreadGuard&) = delete;
    template <class F> void Join(F mustUnblock) noexcept
    {
        if (!t.joinable()) return;
        HANDLE th = static_cast<HANDLE>(t.native_handle());
        while (WaitForSingleObject(th, 50) == WAIT_TIMEOUT) {
            if (mustUnblock()) {
                if (job) TerminateJobObject(job, 1);
                CancelSynchronousIo(th);
            }
        }
        try { t.join(); } catch (...) { t.detach(); }
    }
    ~ThreadGuard() { Join([] { return true; }); }
};
#endif
}  // namespace

Outcome OfflineCanonical15IdentitySession::RestoreAndVerify(const ExportToken& token, const std::string& pgRestoreExe,
                                                            std::unique_ptr<VerifiedBackup>& out, std::string& detail,
                                                            unsigned long timeoutMs) noexcept
{
    // Exception boundary: every resource inside is scope-guarded, so an exception (e.g. std::bad_alloc) unwinds with
    // the process tree killed, threads joined, handles closed and the scratch cleanup attempted; it is translated
    // into Refused with nothing minted.
    try {
        return RestoreAndVerifyImpl(token, pgRestoreExe, out, detail, timeoutMs);
    } catch (const std::exception& x) {
        out.reset();
        try { detail = std::string("exception during restore (nothing minted): ") + x.what(); } catch (...) {}
    } catch (...) {
        out.reset();
        try { detail = "exception during restore (nothing minted)"; } catch (...) {}
    }
    return Outcome::Refused;
}

Outcome OfflineCanonical15IdentitySession::RestoreAndVerifyImpl(const ExportToken& token, const std::string& pgRestoreExe,
                                                                std::unique_ptr<VerifiedBackup>& out, std::string& detail,
                                                                unsigned long timeoutMs)
{
    out.reset();
    detail.clear();
    if (!Owns(token.tag_, token.gen_, token.owner_) || state_ != State::Exported) { detail = "foreign or stale export token"; return Outcome::Refused; }
    if (!artifact_ || !artifact_->Sealed()) { detail = "no sealed artifact in custody"; return Outcome::Refused; }
#ifndef _WIN32
    (void)pgRestoreExe;
    (void)timeoutMs;
    detail = "session restore is only implemented on Windows (fail closed)";
    return Outcome::Io;
#else
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    auto remainingMs = [&]() -> long long {
        const auto r = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        return r > 0 ? r : 0;
    };
    scratchCleanup_ = ScratchCleanup::None;
    scratchName_.clear();
    if (!artifact_->Recheck(detail)) return Outcome::Refused;
    if (!Check(detail)) return Outcome::Io;
    // Tool: absolute drive path to pg_restore.exe, a regular non-reparse file (installed-tool provenance is the
    // caller's configuration; no PATH search, no shell).
    std::wstring exe = Widen(pgRestoreExe);
    std::replace(exe.begin(), exe.end(), L'/', L'\\');
    {
        const auto bs = exe.find_last_of(L'\\');
        const std::wstring base = bs == std::wstring::npos ? exe : exe.substr(bs + 1);
        const DWORD attr = GetFileAttributesW(exe.c_str());
        if (exe.size() < 4 || exe[1] != L':' || exe[2] != L'\\' || exe.find(L"..") != std::wstring::npos ||
            !SameText(base, L"pg_restore.exe") || attr == INVALID_FILE_ATTRIBUTES ||
            (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            detail = "pg_restore must be an absolute path to a regular pg_restore.exe";
            return Outcome::Refused;
        }
    }
    // Custom-format archive only (pg_restore never runs psql meta-commands such as \connect or \!).
    {
        HANDLE h = static_cast<HANDLE>(artifact_->h_);
        LARGE_INTEGER zero{};
        char magic[5]{};
        DWORD got = 0;
        const bool ok = SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) && ReadFile(h, magic, 5, &got, nullptr) && got == 5 &&
                        std::memcmp(magic, "PGDMP", 5) == 0;
        SetFilePointerEx(h, zero, nullptr, FILE_END);
        if (!ok) { detail = "artifact is not a pg_dump custom-format archive"; return Outcome::Refused; }
    }

    // Declaration order == reverse destruction order: on any exit the threads end first, then the process tree is
    // killed and its handles closed, then the scratch cleanup runs, then the connections close, then the watchdog.
    Watchdog wd(deadline);
    // Fresh private scratch database, created by the session (never caller-supplied); a new name per attempt.
    PgTarget st = target_;
    st.dbname = std::string(kRestoreDbPrefix) + tag_.substr(0, 24) + "_" + std::to_string(gen_) + "_" + std::to_string(++attempt_);
    scratchName_ = st.dbname;
    std::string e;
    auto mc = pg::Conn::Open(OwnConninfo(target_, target_.dbname, false, (remainingMs() + 999) / 1000), e);  // maintenance (CREATE DATABASE needs no tx)
    if (!mc || !mc->Idle()) { detail = "maintenance connect: " + e; return Outcome::Io; }
    CancelReg mcReg(wd, *mc, 1);
    if (!mcReg.Ok()) { detail = "maintenance cancel handle unavailable (deadline cannot be enforced; fail closed)"; return Outcome::Io; }
    {
        PgBinding mb;
        if (!ReadBinding(*mc, mb) || mb.addr != binding_.addr || mb.port != binding_.port) { detail = "maintenance binding rejected"; return Outcome::Io; }
    }
#ifdef MMO_PGID_TEST_HOOKS
    testing::RunRestoreHook(testing::RestorePoint::BeforeCreate, st.dbname);
#endif
    // From dispatch until the created OID is recorded the outcome is unknown: report a possible leftover (by name, for
    // the operator; never dropped by name). Also covers an exception thrown in that window.
    scratchCleanup_ = ScratchCleanup::PossibleLeftover;
    const std::string failBefore = mc->LastFailure();
    bool created = mc->Run("CREATE DATABASE " + st.dbname + " TEMPLATE template0");
#ifdef MMO_PGID_TEST_HOOKS
    if (testing::g_createAckLoss) {
        testing::g_createAckLoss = false;
        created = false;  // the server executed CREATE; the reply is lost with the connection
        mc.reset();
    }
#endif
    if (!created) {
        // A definite error reply on a healthy connection means the server did not create it; anything else is unknown.
        // (server SQLSTATE recorded by this very statement, connection still up and idle).
        const bool definite = mc && mc->Idle() && mc->LastFailure() != failBefore && mc->LastFailure().compare(0, 5, "-----") != 0;
        const bool expired = wd.Stop();
        if (definite) {
            scratchCleanup_ = ScratchCleanup::None;
            detail = expired ? "deadline exceeded before the scratch database was created"
                             : "scratch create failed (needs CREATEDB; name must be new): " + mc->LastFailure();
        } else {
            detail = std::string(expired ? "deadline exceeded; " : "") + "CREATE DATABASE outcome unknown (acknowledgement lost): scratch database " +
                     st.dbname + " may exist with an unknown OID; not dropped by name, operator must reconcile";
        }
        return Outcome::Io;
    }
    // Scratch cleanup bound to the CREATED database: OID and owner recorded right after CREATE; the drop runs only while
    // the name still refers to exactly that OID and owner. Fresh connection, fixed budget, never cancelled.
    std::string oid0, owner0, cleanupWhy;
    bool cleanupDone = false;
    auto cleanup = [&]() {
        cleanupDone = true;
        scratchCleanup_ = ScratchCleanup::NotDropped;
        if (oid0.empty()) {
            scratchCleanup_ = ScratchCleanup::PossibleLeftover;
            cleanupWhy = "created OID unknown; refusing a name-bound drop, operator must reconcile";
            return;
        }
        std::string ce;
        auto cc = pg::Conn::Open(OwnConninfo(target_, target_.dbname, false, kScratchCleanupBudgetMs / 1000), ce);
        if (!cc || !cc->Idle()) { cleanupWhy = "cleanup connect: " + ce; return; }
        PgBinding cb;
        if (!ReadBinding(*cc, cb) || cb.addr != binding_.addr || cb.port != binding_.port) { cleanupWhy = "cleanup binding rejected"; return; }
        const std::string budget = std::to_string(kScratchCleanupBudgetMs);
        if (!cc->Run("SET statement_timeout = " + budget) || !cc->Run("SET lock_timeout = " + budget)) { cleanupWhy = "cleanup timeouts"; return; }
#ifdef MMO_PGID_TEST_HOOKS
        testing::RunRestoreHook(testing::RestorePoint::BeforeScratchDrop, st.dbname);
#endif
        auto r = cc->Exec("SELECT oid::text, datdba::text FROM pg_database WHERE datname=$1", {Param::T(st.dbname)});
        if (!r.Ok() || r.Rows() > 1) { cleanupWhy = "scratch identity read failed"; return; }
        if (r.Rows() == 0 || r.Text(0, 0) != oid0 || r.Text(0, 1) != owner0) {
            scratchCleanup_ = ScratchCleanup::IdentityChanged;
            cleanupWhy = r.Rows() == 0 ? "no database has this name any more (created oid " + oid0 + ")"
                                       : "name now refers to oid " + r.Text(0, 0) + " owner " + r.Text(0, 1) + ", created oid " + oid0 +
                                             " owner " + owner0 + "; refused to drop it, operator must reconcile";
            return;
        }
        // Pin (narrows the residual window; PostgreSQL has no DROP DATABASE by OID and DROP DATABASE cannot run in a
        // transaction block, pipeline or multi-statement string, so check+drop cannot be made atomic). A connection TO
        // the scratch database: while it is connected, ALTER DATABASE ... RENAME and a plain DROP DATABASE by anyone
        // fail ("being accessed by other users"); only DROP ... WITH (FORCE) / backend termination can remove the
        // database, and both end the pin. The pin reads the OID of the database it is ACTUALLY connected to
        // (pg_stat_activity.datid of its own backend), which no rename can change.
        auto pin = pg::Conn::Open(OwnConninfo(st, st.dbname, false, kScratchCleanupBudgetMs / 1000), ce);
        if (!pin || !pin->Idle()) { cleanupWhy = "cleanup pin connect: " + ce; return; }
        {
            PgBinding pb;
            if (!ReadBinding(*pin, pb) || pb.addr != binding_.addr || pb.port != binding_.port) { cleanupWhy = "cleanup pin binding rejected"; return; }
        }
        if (!pin->Run("SET statement_timeout = " + budget)) { cleanupWhy = "cleanup pin timeouts"; return; }
        auto pinIdentity = [&](std::string& oid, std::string& owner) {
            auto p = pin->Exec("SELECT a.datid::text, d.datdba::text FROM pg_stat_activity a JOIN pg_database d ON d.oid = a.datid "
                               "WHERE a.pid = pg_backend_pid()");
            if (!p.Ok() || p.Rows() != 1) return false;
            oid = p.Text(0, 0);
            owner = p.Text(0, 1);
            return true;
        };
        std::string pOid, pOwner;
        if (!pinIdentity(pOid, pOwner)) { cleanupWhy = "cleanup pin identity read failed"; return; }
        if (pOid != oid0 || pOwner != owner0) {
            scratchCleanup_ = ScratchCleanup::IdentityChanged;
            cleanupWhy = "pinned database is oid " + pOid + " owner " + pOwner + ", created oid " + oid0 + " owner " + owner0 +
                         "; refused to drop it, operator must reconcile";
            return;
        }
        // Name -> OID again while the pin holds the database (no rename/plain drop possible from here on), then the
        // pin is checked alive right before DROP (a FORCE drop / termination by a privileged principal ends it).
        auto r2 = cc->Exec("SELECT oid::text, datdba::text FROM pg_database WHERE datname=$1", {Param::T(st.dbname)});
        if (!r2.Ok() || r2.Rows() > 1) { cleanupWhy = "scratch identity reread failed"; return; }
        if (r2.Rows() == 0 || r2.Text(0, 0) != oid0 || r2.Text(0, 1) != owner0) {
            scratchCleanup_ = ScratchCleanup::IdentityChanged;
            cleanupWhy = "name no longer refers to the pinned created oid " + oid0 + "; refused to drop it, operator must reconcile";
            return;
        }
        if (!pinIdentity(pOid, pOwner) || pOid != oid0) { cleanupWhy = "cleanup pin lost before DROP; not dropped by name"; return; }
#ifdef MMO_PGID_TEST_HOOKS
        testing::RunRestoreHook(testing::RestorePoint::ScratchDropWindow, st.dbname);
#endif
        // RESIDUAL (DESIGN.md section 8): one client round trip between the pin check above and the server's name
        // lookup inside DROP. Only a principal that may FORCE-drop / terminate backends of a database owned by the
        // session role can act inside it.
        if (!cc->Run("DROP DATABASE " + st.dbname + " WITH (FORCE)")) { cleanupWhy = "DROP failed: " + cc->LastError(); return; }
        // Post-drop detection: if the created OID still exists, the database just dropped was a replacement.
        auto post = cc->Exec("SELECT datname FROM pg_database WHERE oid = $1::oid", {Param::T(oid0)});
        if (!post.Ok()) { cleanupWhy = "post-drop identity check failed"; return; }
        if (post.Rows() != 0) {
            scratchCleanup_ = ScratchCleanup::IdentityChanged;
            cleanupWhy = "SECURITY: DROP removed a database that was NOT the created one; created oid " + oid0 + " still exists as " +
                         post.Text(0, 0) + ", operator must reconcile";
            return;
        }
        scratchCleanup_ = ScratchCleanup::Dropped;
    };
    struct ScratchGuard {
        std::function<void()> fn;
        bool* done;
        ~ScratchGuard() { if (!*done) { try { fn(); } catch (...) {} } }
    } scratchGuard{cleanup, &cleanupDone};
    std::unique_ptr<pg::Conn> sc;  // scratch connection (closed before cleanup)
    std::unique_ptr<CancelReg> scReg;
    auto closeScratch = [&]() { scReg.reset(); sc.reset(); };
    JobGuard job;
    job.wd = &wd;
    auto finish = [&](Outcome o, std::string why) {
        const bool expired = wd.Stop() || remainingMs() == 0;
        if (expired) { o = Outcome::Io; why = "deadline exceeded (" + std::to_string(timeoutMs) + " ms): " + why; }
        job.Kill();
        closeScratch();
        cleanup();
        if (scratchCleanup_ != ScratchCleanup::Dropped) {
            // Drop-before-mint: no evidence unless the scratch copy of the source data is gone.
            if (o == Outcome::Proceed) o = scratchCleanup_ == ScratchCleanup::IdentityChanged ? Outcome::Refused : Outcome::Io;
            why += " [scratch database " + st.dbname + " NOT dropped (" + ToString(scratchCleanup_) + "): " + cleanupWhy + "; evidence not minted]";
        }
        detail = why;
        return o;
    };
    {
        auto r = mc->Exec("SELECT oid::text, datdba::text, datdba = (SELECT oid FROM pg_roles WHERE rolname = current_user) "
                          "FROM pg_database WHERE datname=$1",
                          {Param::T(st.dbname)});
        if (!r.Ok() || r.Rows() != 1 || r.Text(0, 2) != "t") return finish(Outcome::Io, "scratch oid/owner");
        oid0 = r.Text(0, 0);
        owner0 = r.Text(0, 1);
    }
    if (!mc->Run("REVOKE ALL ON DATABASE " + st.dbname + " FROM PUBLIC")) return finish(Outcome::Io, "scratch revoke");
    auto oidOf = [&](std::string& oid) {
        auto r = mc->Exec("SELECT oid::text FROM pg_database WHERE datname=$1", {Param::T(st.dbname)});
        if (!r.Ok() || r.Rows() != 1) return false;
        oid = r.Text(0, 0);
        return true;
    };
    auto openScratch = [&]() {
        closeScratch();
        if (remainingMs() == 0) { e = "deadline"; return false; }
        sc = pg::Conn::Open(OwnConninfo(st, st.dbname, true, (remainingMs() + 999) / 1000), e);
        if (!sc || !sc->Idle()) return false;
        scReg.reset(new CancelReg(wd, *sc, 2));
        if (!scReg->Ok()) { closeScratch(); e = "scratch cancel handle unavailable (deadline cannot be enforced; fail closed)"; return false; }
        return true;
    };
    {
        if (!openScratch()) return finish(Outcome::Io, "scratch connect: " + e);
        auto r = sc->Exec("SELECT (SELECT oid::text FROM pg_database WHERE datname=current_database()), "
                          "(SELECT count(*) FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname NOT IN "
                          "('pg_catalog','information_schema','pg_toast') AND n.nspname NOT LIKE 'pg\\_temp\\_%' AND n.nspname NOT LIKE 'pg\\_toast\\_temp\\_%'), "
                          "(SELECT count(*) FROM pg_namespace WHERE nspname=$1)",
                          {Param::T(target_.schemas[0])});
        if (!r.Ok() || r.Rows() != 1 || r.Text(0, 0) != oid0 || r.I(0, 1) != 0 || r.I(0, 2) != 0)
            return finish(Outcome::Io, "scratch database is not fresh and empty");
        closeScratch();
    }

    // Launch pg_restore inside a kill-on-close job object and feed it the held artifact on stdin from a writer thread.
    const std::string ci = OwnConninfo(st, st.dbname, false, (remainingMs() + 999) / 1000);
    std::wstring cmd = QuoteArg(exe) + L" --format=custom --exit-on-error --single-transaction --no-password --dbname=" +
                       QuoteArg(Widen(ci));
    job.h = CreateJobObjectW(nullptr, nullptr);
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job.h || !SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &li, sizeof li))
            return finish(Outcome::Io, "job object");
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HandleGuard inR, inW, errR, errW;
    if (!CreatePipe(&inR.h, &inW.h, &sa, 1u << 16)) return finish(Outcome::Io, "stdin pipe");
    if (!CreatePipe(&errR.h, &errW.h, &sa, 1u << 16)) return finish(Outcome::Io, "stderr pipe");
    SetHandleInformation(inW.h, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR.h, HANDLE_FLAG_INHERIT, 0);
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<unsigned char> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    HANDLE inherit[2] = {inR.h, errW.h};
    bool attrsOk = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                   UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = inR.h;
    si.StartupInfo.hStdOutput = errW.h;
    si.StartupInfo.hStdError = errW.h;
    si.lpAttributeList = attrs;
    std::vector<wchar_t> env = ScrubbedEnvironment();
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    PROCESS_INFORMATION pi{};
    const bool started = attrsOk && CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
                                                   CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                                                   env.data(), nullptr, &si.StartupInfo, &pi);
    if (attrsOk) DeleteProcThreadAttributeList(attrs);
    HandleGuard proc, pthread;
    proc.h = started ? pi.hProcess : nullptr;
    pthread.h = started ? pi.hThread : nullptr;
    inR.Close();
    errW.Close();
    if (!started) return finish(Outcome::Io, "pg_restore launch failed");
    // The whole tree is in the job before the child runs a single instruction.
    if (!AssignProcessToJobObject(job.h, proc.h)) {
        TerminateProcess(proc.h, 1);
        return finish(Outcome::Io, "pg_restore job assignment failed");
    }
    wd.AttachJob(job.h);
    if (ResumeThread(pthread.h) == DWORD(-1)) return finish(Outcome::Io, "pg_restore resume failed");
    std::string errText, streamedSha, serr;
    uint64_t streamedLen = 0;
    bool streamed = false;
    std::exception_ptr writerExc;
#ifdef MMO_PGID_TEST_HOOKS
    struct HeldRestore {
        void** slot;
        void* held;
        HANDLE sub = INVALID_HANDLE_VALUE;
        void Restore() noexcept
        {
            if (sub != INVALID_HANDLE_VALUE) { *slot = held; CloseHandle(sub); sub = INVALID_HANDLE_VALUE; }
        }
        ~HeldRestore() { Restore(); }
    } heldRestore{&artifact_->h_, artifact_->h_};
    if (!testing::g_substitute.empty()) {
        heldRestore.sub = CreateFileW(Widen(testing::g_substitute).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        testing::g_substitute.clear();
        if (heldRestore.sub != INVALID_HANDLE_VALUE) artifact_->h_ = heldRestore.sub;
    }
#endif
    ThreadGuard reader, writer;
    reader.job = job.h;
    writer.job = job.h;
    reader.t = std::thread([&]() {
        try {
            char b[4096];
            DWORD got = 0;
            while (ReadFile(errR.h, b, sizeof b, &got, nullptr) && got > 0)
                if (errText.size() < 8192) errText.append(b, std::min<std::size_t>(got, 8192 - errText.size()));
        } catch (...) {
        }
    });
    writer.t = std::thread([&]() {
        try {
            streamed = artifact_->Hash(streamedSha, streamedLen, serr, inW.h);
        } catch (...) {
            streamed = false;
            writerExc = std::current_exception();
        }
        inW.Close();  // EOF for pg_restore
    });
#ifdef MMO_PGID_TEST_HOOKS
    testing::MaybeThrow(testing::ThrowPoint::AfterLaunch);
#endif
    // Wait for the child, bounded by the deadline. If the writer ends first with a failure, the child is killed.
    bool writerDone = false, exited = false;
    while (!exited) {
        const long long rem = remainingMs();
        if (rem == 0 || wd.Expired()) break;
        HANDLE hs[2] = {proc.h, static_cast<HANDLE>(writer.t.native_handle())};
        const DWORD w = WaitForMultipleObjects(writerDone ? 1 : 2, hs, FALSE, DWORD(std::min<long long>(rem, 1000)));
        if (w == WAIT_OBJECT_0) exited = true;
        else if (w == WAIT_OBJECT_0 + 1) {
            writer.Join([] { return false; });
            writerDone = true;
            if (writerExc) std::rethrow_exception(writerExc);
            if (!streamed) break;  // tool stopped reading / stream failure: kill below
        } else if (w != WAIT_TIMEOUT) break;
    }
    job.Kill();  // after a normal exit this only removes stragglers; otherwise it ends the tree
    auto unblock = [&]() { return true; };
    writer.Join(unblock);
    reader.Join(unblock);
#ifdef MMO_PGID_TEST_HOOKS
    heldRestore.Restore();  // the stream is over: custody checks below see the held handle again
#endif
    if (writerExc) std::rethrow_exception(writerExc);
    DWORD code = 1;
    if (exited) GetExitCodeProcess(proc.h, &code);
    if (!exited && streamed) return finish(Outcome::Io, "pg_restore did not finish");
    if (!streamed) return finish(Outcome::Refused, "artifact stream: " + serr);
    if (code != 0) return finish(Outcome::Refused, "pg_restore of the held artifact failed (exit " + std::to_string(code) + "): " + errText);
    if (streamedSha != artifact_->Sha256Hex() || streamedLen != artifact_->Length())
        return finish(Outcome::Refused, "bytes fed to pg_restore differ from the sealed artifact");

    // Compare the scratch restore with the exported snapshot (every statement cancellable by the watchdog).
    std::string oid1;
    if (!oidOf(oid1) || oid1 != oid0) return finish(Outcome::Refused, "scratch database was replaced during the restore");
    {
        if (!openScratch()) return finish(Outcome::Io, "scratch reconnect: " + e);
        // pg_restore has exited; its backend may still be finishing its exit. Wait (bounded) until this session's
        // connection is the only one; a connection that persists is foreign and refuses.
        bool alone = false;
        for (int i = 0; i < 300 && !alone && remainingMs() > 0; ++i) {
            auto r = sc->Exec("SELECT (SELECT oid::text FROM pg_database WHERE datname=current_database()), "
                              "(SELECT count(*) FROM pg_stat_activity WHERE datname=current_database() AND pid<>pg_backend_pid())");
            if (!r.Ok() || r.Rows() != 1 || r.Text(0, 0) != oid0) return finish(Outcome::Refused, "scratch database identity changed");
            alone = r.I(0, 1) == 0;
            if (!alone) Sleep(DWORD(std::min<long long>(100, remainingMs())));
        }
        if (!alone) return finish(Outcome::Refused, "scratch database has a foreign connection");
#ifdef MMO_PGID_TEST_HOOKS
        testing::RunRestoreHook(testing::RestorePoint::BeforeCompare, st.dbname);
#endif
        std::string why;
        const Outcome o = CompareRestored(*sc, why);
        if (o != Outcome::Proceed) return finish(o, why);
    }
    // Drop the scratch copy BEFORE minting; any cleanup failure refuses to mint.
    const std::string okWhy = "session restore of the held artifact (" + std::to_string(streamedLen) + " bytes, sha256 " + streamedSha +
                              ") equals the exported snapshot";
    const Outcome fo = finish(Outcome::Proceed, okWhy);
    if (fo != Outcome::Proceed) return fo;
    if (!artifact_->Recheck(serr)) { detail = "custody after restore: " + serr; return Outcome::Refused; }
    if (!Check(serr)) { detail = serr; return Outcome::Io; }
    std::unique_ptr<VerifiedBackup> ev(new VerifiedBackup(this, tag_, gen_, artifact_->Sha256Hex(), artifact_->Length()));
    std::string msg = okWhy + "; scratch database dropped before minting";
    // Nothing below can throw: the evidence exists only if the whole call succeeds.
    detail.swap(msg);
    out = std::move(ev);
    state_ = State::Verified;
    return Outcome::Proceed;
#endif
}

Outcome OfflineCanonical15IdentitySession::CommitIdentity(const VerifiedBackup& ev, std::string& detail) noexcept
{
    // Exception boundary (C ABI safe: nothing escapes). The result code follows the COMMIT phase reached:
    //   Before      -> Io(52): COMMIT never dispatched; the backend is closed, so the open transaction is aborted.
    //   Dispatched  -> Unknown(51): COMMIT may have executed; reconcile with the SAME id (never a generic 52).
    //   AckCommit   -> Committed(0): the server acknowledged COMMIT; only diagnostics were lost.
    //   AckRollback -> Io(52): the server answered ROLLBACK; nothing committed.
    commitPhase_ = CommitPhase::Before;
    try {
        return CommitIdentityImpl(ev, detail);
    } catch (...) {
    }
    const CommitPhase ph = commitPhase_;
    Outcome o = Outcome::Io;
    const char* why = "exception before COMMIT dispatch (nothing committed; backend closed)";
    if (ph == CommitPhase::AckCommit) {
        state_ = State::Done;
        o = Outcome::Committed;
        why = "identity committed (COMMIT acknowledged; exception while building the diagnostic)";
    } else {
        if (ph == CommitPhase::Dispatched) {
            o = Outcome::Unknown;
            why = "exception after COMMIT dispatch: outcome unknown; reconcile with the SAME id (reopen + probe)";
        } else if (ph == CommitPhase::AckRollback) {
            why = "exception after COMMIT was answered with ROLLBACK (nothing committed; backend closed)";
        }
        Lose();
    }
    try { detail = why; } catch (...) {}
    return o;
}

Outcome OfflineCanonical15IdentitySession::CommitIdentityImpl(const VerifiedBackup& ev, std::string& detail)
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
#ifdef MMO_PGID_TEST_HOOKS
    testing::MaybeCommitThrow(testing::CommitThrowPoint::InTx);
#endif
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
    // From here the outcome may be unknown: mark the attempt BEFORE dispatch (never safe to retry with a new id).
    state_ = State::Failed;
#ifdef MMO_PGID_TEST_HOOKS
    const testing::AckLoss loss = testing::g_ackLoss;
    testing::g_ackLoss = testing::AckLoss::None;
    if (loss == testing::AckLoss::BeforeCommit) {
        detail = "COMMIT acknowledgement lost: outcome unknown; reconcile with the SAME id (reopen + probe)";
        Lose();
        return Outcome::Unknown;
    }
#endif
    commitPhase_ = CommitPhase::Dispatched;  // before dispatch: any exception from here on is Unknown(51)
    auto cr = c_->Exec("COMMIT");
    bool ackLost = false;
#ifdef MMO_PGID_TEST_HOOKS
    ackLost = loss == testing::AckLoss::AfterCommit;
    testing::MaybeCommitThrow(testing::CommitThrowPoint::AfterDispatch);
#endif
    if (!ackLost && cr.Ok() && cr.CmdStatus() == "COMMIT") {
        commitPhase_ = CommitPhase::AckCommit;
        state_ = State::Done;
#ifdef MMO_PGID_TEST_HOOKS
        testing::MaybeCommitThrow(testing::CommitThrowPoint::AfterAck);
#endif
        detail = tableAbsent_ ? "identity table created and row committed" : "identity row committed";
        return Outcome::Committed;
    }
    if (!ackLost && cr.Ok() && cr.CmdStatus() == "ROLLBACK") {
        commitPhase_ = CommitPhase::AckRollback;
        return fail(Outcome::Io, "COMMIT rolled back");
    }
    state_ = State::Failed;
    detail = "COMMIT acknowledgement lost: outcome unknown; reconcile with the SAME id (reopen + probe)";
    Lose();
    return Outcome::Unknown;
}

}  // namespace mmo::persist::offline_identity
