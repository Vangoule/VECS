// Tests for strict mode. Must be compiled with /DVECS_REQUIRE_TRIVIAL_COMPONENTS (as its own program).
// Build: cl /std:c++20 /EHsc /DVECS_REQUIRE_TRIVIAL_COMPONENTS /I include tests/trivial_components_test.cpp src/vecs/core/*.cpp
#ifndef VECS_REQUIRE_TRIVIAL_COMPONENTS
#error "Compile this test with VECS_REQUIRE_TRIVIAL_COMPONENTS defined"
#endif

#include <vecs/vecs.hpp>

#include <cstdio>
#include <memory>
#include <string>

using namespace VECS;

/* Allowed: plain data, with or without initialisers and constructors. */
struct Position : Component { float x = 0, y = 0, z = 0; };
struct WithCtor : Component
{
	float x, y;
	WithCtor() : x(0), y(0) {}
	WithCtor(float a, float b) : x(a), y(b) {}
};
struct Tag : Component {};
struct Fixed : Component { char name[32] = {}; int ids[4] = {}; };

/* Rejected: owns heap memory or has virtual functions. */
struct Named : Component { std::string name; };
struct Owning : Component { std::unique_ptr<int> data; };
struct Virtual : Component { virtual ~Virtual() = default; float x = 0; };

/* Explicitly opted out. */
struct Label : Component { std::string text; };
template<> inline constexpr bool VECS::allowNonTrivialComponent<Label> = true;

static_assert(isComponentType<Position>);
static_assert(isComponentType<WithCtor>);
static_assert(isComponentType<Tag>);
static_assert(isComponentType<Fixed>);
static_assert(!isComponentType<Named>, "std::string member must be rejected in strict mode");
static_assert(!isComponentType<Owning>, "std::unique_ptr member must be rejected in strict mode");
static_assert(!isComponentType<Virtual>, "virtual functions must be rejected in strict mode");
static_assert(isComponentType<Label>, "allowNonTrivialComponent opt-out must be accepted");

/* The whole API is constrained, so rejected types cannot be used anywhere. */
template<typename T>
concept attachable = requires(Universe& u, Entity e, T c) { u.attachComponent(e, std::move(c)); };
template<typename T>
concept iterable = requires(Universe& u) { u.eachComponent<T>([](T&) {}); };
static_assert(attachable<Position> && iterable<Position>);
static_assert(!attachable<Named> && !iterable<Named>);
static_assert(attachable<Label> && iterable<Label>);

int main()
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	u.emplaceComponent<Position>(e, 1.0f, 2.0f, 3.0f);
	u.emplaceComponent<Label>(e, std::string("opted out"));
	bool ok = u.getComponent<Position>(e)->y == 2.0f && u.getComponent<Label>(e)->text == "opted out";
	std::printf("  [%s] strict mode: trivial components accepted, opt-out works, others rejected at compile time\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
