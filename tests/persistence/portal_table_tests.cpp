// PortalTable: parse, every validation error (with its line), lookup. Usage: portal_table_tests [scratch dir]
#include "PortalTable.h"

#include <cstdio>
#include <fstream>
#include <string>

using namespace mmo::core;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static PortalTable::Config Sized()
{
    PortalTable::Config c;
    c.mapSizes[1] = { 100.f, 100.f };
    c.mapSizes[2] = { 50.f, 50.f };
    return c;
}

static void ExpectError(const std::string& text, PortalError e, size_t line, const PortalTable::Config& cfg = Sized())
{
    PortalTable t;
    const auto r = t.LoadText(text, cfg);
    CHECK(r.error == e);
    CHECK(r.line == line);
    CHECK(e == PortalError::Ok ? t.Size() == 1 : t.Size() == 0);
    if (r.error != e || r.line != line)
        std::printf("  got error=%s line=%zu for expected %s line %zu\n", PortalErrorText(r.error), r.line, PortalErrorText(e), line);
}

int main(int argc, char** argv)
{
    const std::string good =
        "# portals\n"
        "\n"
        "portal 10 1 10 10 12 12 -> 7 2 9 5 5\n"
        "  portal\t11 1 20 20 21.5 22 -> 7 2 9 6.5 6 30\r\n"
        "portal 12 2 0 0 2 2 -> 7 1 9 50 50\n";
    {
        PortalTable t;
        const auto r = t.LoadText(good, Sized());
        CHECK(r.ok());
        CHECK(t.Size() == 3);
        const PortalDef* a = t.ById(11);
        CHECK(a && a->srcMap == 1 && a->x1 == 21.5f && a->world == 7 && a->map == 2 && a->region == 9 && a->tx == 6.5f && a->minLevel == 30);
        CHECK(t.ById(10) && t.ById(10)->minLevel == 0);
        CHECK(t.ById(99) == nullptr);
        // Lookup: half-open rects, per map.
        CHECK(t.Find(1, 10.f, 10.f) && t.Find(1, 10.f, 10.f)->id == 10);
        CHECK(t.Find(1, 11.99f, 11.99f) && t.Find(1, 11.99f, 11.99f)->id == 10);
        CHECK(t.Find(1, 12.f, 11.f) == nullptr);
        CHECK(t.Find(1, 9.99f, 11.f) == nullptr);
        CHECK(t.Find(2, 10.5f, 10.5f) == nullptr);  // other map
        CHECK(t.Find(2, 1.f, 1.f) && t.Find(2, 1.f, 1.f)->id == 12);
        CHECK(t.Find(1, 21.f, 21.f) && t.Find(1, 21.f, 21.f)->id == 11);
        CHECK(t.Find(1, -1.f, 10.f) == nullptr);
        CHECK(t.Find(1, 1e30f, 10.f) == nullptr);
        CHECK(t.Find(3, 10.5f, 10.5f) == nullptr);
        // Rect crossing a cell border (cell 16): found from both cells.
        PortalTable c;
        CHECK(c.LoadText("portal 1 1 14 14 18 18 -> 1 2 1 1 1\n", Sized()).ok());
        CHECK(c.Find(1, 15.f, 15.f) && c.Find(1, 17.f, 17.f) && c.Find(1, 15.f, 17.f) && !c.Find(1, 18.f, 17.f));
        // A failed load keeps the previous table.
        CHECK(!t.LoadText("portal x\n", Sized()).ok());
        CHECK(t.Size() == 3 && t.Find(1, 10.f, 10.f));
        // Empty / comments only: ok, nothing found.
        PortalTable e;
        CHECK(e.LoadText("# nothing\n\n", Sized()).ok() && e.Size() == 0 && !e.Find(1, 1, 1));
        // Self loop explicitly allowed.
        PortalTable::Config sl = Sized();
        sl.allowSelfLoop = true;
        PortalTable s;
        CHECK(s.LoadText("portal 1 1 0 0 2 2 -> 1 1 1 50 50\n", sl).ok());
        // Unknown target size: no bounds check on the target.
        PortalTable u;
        CHECK(u.LoadText("portal 1 1 0 0 2 2 -> 1 7 1 60000 60000\n", Sized()).ok());
        // Describe: line number + fixed text, never the line itself.
        PortalTable d;
        const auto r2 = d.LoadText("portal 1 1 0 0 2 2 -> 1 2 1 1 1\nportal SECRET-TOKEN\n", Sized());
        CHECK(r2.error == PortalError::Syntax && r2.line == 2);
        CHECK(r2.Describe().find("line 2:") == 0 && r2.Describe().find("SECRET") == std::string::npos);
    }

    // ---- every validation error, with its line ----
    const std::string ok1 = "portal 1 1 0 0 2 2 -> 1 2 1 1 1\n";
    ExpectError(ok1 + "portal 2 1 4 4 6\n", PortalError::Syntax, 2);
    ExpectError("portl 2 1 4 4 6 6 -> 1 2 1 1 1\n", PortalError::Syntax, 1);
    ExpectError("portal 2 1 4 4 6 6 => 1 2 1 1 1\n", PortalError::Syntax, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 1 1 5 6\n", PortalError::Syntax, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 1 1\x01\n", PortalError::Syntax, 1);
    ExpectError("portal -2 1 4 4 6 6 -> 1 2 1 1 1\n", PortalError::BadNumber, 1);
    ExpectError("portal 2 1 4 4 6 6e1 -> 1 2 1 1 1\n", PortalError::BadNumber, 1);
    ExpectError("portal 2 1 4 nan 6 6 -> 1 2 1 1 1\n", PortalError::BadNumber, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 1 -1\n", PortalError::BadNumber, 1);
    ExpectError("portal 2 1 4 4 6 70000 -> 1 2 1 1 1\n", PortalError::BadNumber, 1);
    ExpectError("portal 2 0 4 4 6 6 -> 1 2 1 1 1\n", PortalError::BadNumber, 1);
    ExpectError("portal 99999999999 1 4 4 6 6 -> 1 2 1 1 1\n", PortalError::BadNumber, 1);
    ExpectError("portal 0 1 4 4 6 6 -> 1 2 1 1 1\n", PortalError::BadId, 1);
    ExpectError(ok1 + "\nportal 1 1 4 4 6 6 -> 1 2 1 1 1\n", PortalError::DuplicateId, 3);
    ExpectError("portal 2 1 6 4 6 6 -> 1 2 1 1 1\n", PortalError::BadRect, 1);
    ExpectError("portal 2 1 4 7 6 6 -> 1 2 1 1 1\n", PortalError::BadRect, 1);
    ExpectError("portal 2 1 0 0 65 1 -> 1 2 1 1 1\n", PortalError::RectTooLarge, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 0 2 1 1 1\n", PortalError::BadTarget, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 0 1 1\n", PortalError::BadTarget, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 0 1 1 1\n", PortalError::BadTarget, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 70000 1 1 1\n", PortalError::BadTarget, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 1 1 0\n", PortalError::BadMinLevel, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 1 1 1001\n", PortalError::BadMinLevel, 1);
    ExpectError(ok1 + "portal 2 1 1 1 3 3 -> 1 2 1 1 1\n", PortalError::Overlap, 2);
    ExpectError("portal 2 1 99 4 101 6 -> 1 2 1 1 1\n", PortalError::SourceOutOfBounds, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 50 1\n", PortalError::TargetOutOfBounds, 1);
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 1 49.5\n", PortalError::Ok, 0);  // inside (49.5 < 50)
    ExpectError("portal 2 1 4 4 6 6 -> 1 1 1 1 1\n", PortalError::SelfLoop, 1);
    // Target spawn inside a portal of the target map (ping-pong), reported on the portal whose target is bad.
    ExpectError("portal 2 1 4 4 6 6 -> 1 2 1 1 1\nportal 3 2 0 0 2 2 -> 1 1 1 50 50\n", PortalError::TargetInPortal, 1);
    ExpectError(std::string(300, 'x') + "\n", PortalError::LineTooLong, 1);
    {
        std::string many;
        for (size_t i = 0; i < kMaxPortalLines + 1; i++) many += "#\n";
        ExpectError(many, PortalError::TooManyLines, kMaxPortalLines + 1);
    }
    {
        // kMaxPortalsPerMap on map 1 (unsized map 9 so the 10x10 grid of tiny rects fits), then one more.
        PortalTable::Config cfg;
        std::string text;
        uint32_t id = 1;
        for (size_t i = 0; i < kMaxPortalsPerMap + 1; i++, id++) {
            const size_t x = (i % 64) * 3, y = (i / 64) * 3;
            text += "portal " + std::to_string(id) + " 9 " + std::to_string(x) + " " + std::to_string(y) + " " +
                    std::to_string(x + 1) + " " + std::to_string(y + 1) + " -> 1 2 1 1 1\n";
        }
        ExpectError(text, PortalError::TooManyPerMap, kMaxPortalsPerMap + 1, cfg);
        // kMaxPortals over several maps, then one more.
        text.clear();
        id = 1;
        for (size_t i = 0; i < kMaxPortals + 1; i++, id++) {
            const size_t map = 10 + i / 200, k = i % 200;
            const size_t x = (k % 50) * 3, y = (k / 50) * 3;
            text += "portal " + std::to_string(id) + " " + std::to_string(map) + " " + std::to_string(x) + " " +
                    std::to_string(y) + " " + std::to_string(x + 1) + " " + std::to_string(y + 1) + " -> 1 2 1 1 1\n";
        }
        ExpectError(text, PortalError::TooManyPortals, kMaxPortals + 1, cfg);
    }

    // ---- LoadFile ----
    const std::string dir = argc > 1 ? argv[1] : ".";
    {
        const std::string path = dir + "/portal_table_tests.txt";
        { std::ofstream f(path, std::ios::binary); f << good; }
        PortalTable t;
        CHECK(t.LoadFile(path, Sized()).ok() && t.Size() == 3);
        std::remove(path.c_str());
        const auto r = t.LoadFile(dir + "/does-not-exist-portals.txt", Sized());
        CHECK(r.error == PortalError::Io && r.line == 0 && t.Size() == 3);
    }

    // ---- Shipped sample table for the two-map E2E (Server/Data/portals_two_maps.txt), maps 1 and 2 are 1000x1000 ----
#ifdef MMO_PORTAL_SAMPLE_TABLE
    {
        PortalTable::Config cfg;
        cfg.mapSizes[1] = { 1000.f, 1000.f };
        cfg.mapSizes[2] = { 1000.f, 1000.f };
        PortalTable t;
        const auto r = t.LoadFile(MMO_PORTAL_SAMPLE_TABLE, cfg);
        CHECK(r.ok() && r.line == 0);
        CHECK(t.Size() == 2);
        const PortalDef* a = t.Find(1, 904.f, 504.f);
        CHECK(a && a->id == 101 && a->world == 1 && a->map == 2 && a->region == 1 && a->tx == 120.f && a->ty == 504.f);
        const PortalDef* b = t.Find(2, 94.f, 504.f);
        CHECK(b && b->id == 201 && b->world == 1 && b->map == 1 && b->region == 1 && b->tx == 880.f && b->ty == 504.f);
        CHECK(!t.Find(1, 94.f, 504.f) && !t.Find(2, 904.f, 504.f));
        CHECK(!t.Find(2, 120.f, 504.f) && !t.Find(1, 880.f, 504.f));  // spawns are outside every rect
    }
#else
    CHECK(!"MMO_PORTAL_SAMPLE_TABLE not defined");
#endif

    std::printf("portal_table_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
