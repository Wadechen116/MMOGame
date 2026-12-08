#include "MovementRules.h"
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>

void Check(bool condition, const char* message)
{
    if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

bool Move(MovementRules::Budget& budget, float& x, float& y, float targetX, float targetY,
          uint64_t now, int32_t hp = 100)
{
    return MovementRules::Move(budget, x, y, targetX, targetY, now, hp, 3, 0.5f, 0.5f, 99.5f, 99.5f);
}

int main()
{
    MovementRules::Budget budget;
    budget.Reset(1000);
    float x = 50, y = 50;
    Check(Move(budget, x, y, 99, 50, 1000) && x == 50, "First packet earns no movement credit");
    Move(budget, x, y, 99, 50, 1100);
    Check(std::abs(x - 50.3f) < 1e-5f, "100ms grants speed times elapsed distance");
    const float once = x;
    for (int i = 0; i < 100000; ++i) Move(budget, x, y, 99, 50, 1100);
    Check(x == once, "Packet spam at same time cannot grant more distance");
    for (uint64_t now = 1101; now <= 2000; ++now) Move(budget, x, y, 99, 50, now);
    Check(x <= 53.0001f && x > 52.99f, "Total travel over one second stays within speed bound");

    budget.Reset(2000); x = 50; y = 50;
    Move(budget, x, y, 99, 99, 2100);
    Check(std::abs(std::hypot(x - 50, y - 50) - 0.3f) < 1e-5f, "Diagonal speed is normalized");
    // Exercise rounded endpoints at several positions, directions and tick
    // durations. A legal clamped move must progress without creating credit.
    for (float start : {1.0f, 50.0f, 80.0f}) {
        for (float direction : {-1.0f, 1.0f}) {
            for (uint64_t elapsed : {uint64_t(1), uint64_t(33), uint64_t(100)}) {
                budget.Reset(1000); x = start; y = start;
                const float target = direction < 0 ? 0.5f : 99.5f;
                Move(budget, x, y, target, target, 1000 + elapsed);
                const double actual = std::hypot(double(x) - start, double(y) - start);
                const double credit = 3.0 * elapsed / 1000.0;
                Check(actual > credit * 0.99, "Rounded diagonal move must make progress");
                Check(actual <= credit, "Rounded endpoint must not exceed earned credit");
                const float firstX = x, firstY = y;
                for (int repeat = 0; repeat < 1000; ++repeat)
                    Move(budget, x, y, target, target, 1000 + elapsed);
                Check(x == firstX && y == firstY, "Rounded residual credit cannot be spent twice");
            }
        }
    }
    budget.Reset(2000); x = 50; y = 50;
    Move(budget, x, y, 99, 50, 100000);
    Check(std::abs(x - 50.75f) < 1e-5f, "Long idle cannot bank unbounded teleport distance");
    const float before = x;
    Check(!Move(budget, x, y, 99, 50, 100100, 0) && x == before, "Dead players cannot move");
    Move(budget, x, y, 99, 50, 100100);
    Check(x == before, "Dead move attempt clears accumulated credit");
    Check(!Move(budget, x, y, 99, 50, 100099) && x == before, "Reversed clock fails safely");
    Check(!Move(budget, x, y, std::numeric_limits<float>::quiet_NaN(), 50, 100200) && x == before,
          "NaN coordinates cannot poison authoritative state");
    Check(!Move(budget, x, y, std::numeric_limits<float>::infinity(), 50, 100200) && x == before,
          "Infinite coordinates denied");
    budget.Reset(1000); x = 99.4f; y = 50;
    Move(budget, x, y, 1000, 50, 1100);
    Check(x == 99.5f, "Map bounds clamp authoritative position");
    budget.Reset(1000); x = 50; y = 50;
    Move(budget, x, y, 50.1f, 50, 1100);
    Move(budget, x, y, 50.2f, 50, 1100);
    Move(budget, x, y, 99, 50, 1100);
    Check(std::abs(x - 50.3f) < 1e-5f, "Multiple packets share one elapsed-time budget");
    std::cout << "Movement authority tests passed\n";
}
