// StoreFactory: URL parsing, password refusal/redaction, SQLite open through the interface (owner: Claude).
#include "StoreFactory.h"

#include <cstdio>
#include <string>

using namespace mmo::store;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(int argc, char** argv)
{
    const std::string dir = argc > 1 ? argv[1] : ".";
    CHECK(ParseBackendUrl("game.db").kind == BackendKind::Sqlite);
    CHECK(ParseBackendUrl("sqlite:a/b.db").target == "a/b.db");
    CHECK(ParseBackendUrl("sqlite:").kind == BackendKind::Invalid);
    CHECK(ParseBackendUrl("postgres:host=x dbname=y").kind == BackendKind::Postgres);
    CHECK(ParseBackendUrl("postgres:host=x dbname=y").target == "host=x dbname=y");
    CHECK(ParseBackendUrl("mysql://x").kind == BackendKind::Invalid);
    CHECK(ParseBackendUrl("").kind == BackendKind::Invalid);
    CHECK(ParseBackendUrl("mysql:foo").kind == BackendKind::Invalid);
    CHECK(ParseBackendUrl("C:\\data\\game.db").kind == BackendKind::Sqlite);
    CHECK(ConninfoHasPassword("host=h password=***"));
    CHECK(ConninfoHasPassword("host=h PassWord = 'x y'"));
    CHECK(ConninfoHasPassword("postgresql://u:pw@h/db"));
    CHECK(!ConninfoHasPassword("host=h user=u dbname=d"));
    CHECK(!ConninfoHasPassword("host=h    user=u   dbname=d"));  // extra whitespace is not a password
    CHECK(RedactConninfo("postgresql://u:secretpw@h/db") == "postgresql://***");
    CHECK(RedactConninfo("postgres://h/db?password=secretpw").find("secretpw") == std::string::npos);
    CHECK(RedactConninfo("host=h password=alpha\\ beta user=u") == "host=h password=*** user=u");
    CHECK(RedactConninfo("host=h password=alpha\\ beta").find("beta") == std::string::npos);

    CHECK(RedactConninfo("host=h user=u") == "host=h user=u");
    CHECK(RedactConninfo("host=h password=s3cret user=u") == "host=h password=*** user=u");
    CHECK(RedactConninfo("PASSWORD = 'a b\\' c' dbname=d") == "password=*** dbname=d");
    CHECK(RedactConninfo("host=h password=x").find("x") == std::string::npos);

    std::string err;
    CHECK(OpenWorldStore("postgres:host=127.0.0.1 password=leak", err) == nullptr);
    CHECK(err.find("leak") == std::string::npos);
    CHECK(OpenWorldStore("postgres:host=h password=***", err) == nullptr);
    CHECK(OpenWorldStore("mysql:foo", err) == nullptr);
    err.clear();
    CHECK(OpenWorldStore("ftp://nope", err) == nullptr && !err.empty());

    const std::string path = dir + "/factory_test.db";
    std::remove(path.c_str());
    auto s = OpenWorldStore("sqlite:" + path, err);
    CHECK(s != nullptr);
    if (s) {
        auto l = s->Acquire({1, 1, 1}, {7, 1}, 1000);
        CHECK(std::holds_alternative<Lease>(l) && std::get<Lease>(l).epoch == 1);
        auto seq = s->Append({{1, 1, 1}, {7, 1}, 1}, {9, 9}, 0, {{0, 0, 1, "x"}}, {});
        CHECK(std::holds_alternative<uint64_t>(seq) && std::get<uint64_t>(seq) == 1);
    }
    s.reset();
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    std::printf("store_factory_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
