// Tests for src/util/FlickDirection.h (which way HitFlick turns the view). No game dependencies:
//
//   g++ -std=c++20 -Wall -Wextra -Isrc tests/FlickDirectionTest.cpp -o flick_direction_test && ./flick_direction_test

#include "util/FlickDirection.h"

#include <cmath>
#include <cstdio>

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(cond)) {                                                                                                 \
            ++failures;                                                                                                \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);                                                        \
        }                                                                                                              \
    } while (0)

static bool near(float a, float b, float eps = 0.001f) { return std::fabs(a - b) < eps; }

// The unit vector a player with this yaw looks along (same convention HitFlick uses: yaw 0 faces +Z, bigger yaw = right).
struct V { float x, z; };
static V forward(float yaw) {
    const float r = yaw * 3.14159265358979f / 180.f;
    return { -std::sin(r), std::cos(r) };
}
static V rightOf(float yaw) {
    const float r = yaw * 3.14159265358979f / 180.f;
    return { -std::cos(r), -std::sin(r) };
}
static float dot(V a, V b) { return a.x * b.x + a.z * b.z; }

static void testDefaultAngles() {
    float out = 0.f;
    CHECK(FlickDirection::fixedYaw(FlickDirection::Right, 30.f, 90.f, out) && near(out, 120.f));
    CHECK(FlickDirection::fixedYaw(FlickDirection::Left, 30.f, 90.f, out) && near(out, -60.f));
    CHECK(FlickDirection::fixedYaw(FlickDirection::Back, 30.f, 90.f, out) && near(out, -150.f));
}

static void testSidesReallyAreLeftAndRight() {
    // Whatever way you are facing, the flicked view must look along your right (or left, or backward) direction.
    for (float facing = -180.f; facing <= 180.f; facing += 15.f) {
        float out = 0.f;

        CHECK(FlickDirection::fixedYaw(FlickDirection::Right, facing, 90.f, out));
        CHECK(near(dot(forward(out), rightOf(facing)), 1.f));

        CHECK(FlickDirection::fixedYaw(FlickDirection::Left, facing, 90.f, out));
        CHECK(near(dot(forward(out), rightOf(facing)), -1.f));

        CHECK(FlickDirection::fixedYaw(FlickDirection::Back, facing, 90.f, out));
        CHECK(near(dot(forward(out), forward(facing)), -1.f));
    }
}

static void testAngleSetting() {
    float out = 0.f;
    CHECK(FlickDirection::fixedYaw(FlickDirection::Right, 0.f, 45.f, out) && near(out, 45.f));
    CHECK(FlickDirection::fixedYaw(FlickDirection::Left, 0.f, 45.f, out) && near(out, -45.f));
    // Back ignores the angle.
    CHECK(FlickDirection::fixedYaw(FlickDirection::Back, 0.f, 45.f, out) && near(std::fabs(out), 180.f));
}

static void testWrapAround() {
    float out = 0.f;
    // Turning right from 170 degrees crosses the 180 line: the result must stay in (-180, 180].
    CHECK(FlickDirection::fixedYaw(FlickDirection::Right, 170.f, 90.f, out) && near(out, -100.f));
    CHECK(FlickDirection::fixedYaw(FlickDirection::Left, -170.f, 90.f, out) && near(out, 100.f));
    CHECK(FlickDirection::fixedYaw(FlickDirection::Back, 170.f, 90.f, out) && near(out, -10.f));
}

static void testTargetMovementIsNotFixed() {
    float out = 123.f;
    CHECK(!FlickDirection::fixedYaw(FlickDirection::TargetMovement, 30.f, 90.f, out));
    CHECK(near(out, 123.f)); // untouched
    CHECK(!FlickDirection::fixedYaw(99, 30.f, 90.f, out));
}

int main() {
    testDefaultAngles();
    testSidesReallyAreLeftAndRight();
    testAngleSetting();
    testWrapAround();
    testTargetMovementIsNotFixed();

    std::printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
