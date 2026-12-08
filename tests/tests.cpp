// VECS unit tests: storage, entities, deferred requests, iteration, events, systems, memory policy,
// groups, threading and snapshots. Run without arguments; exits non-zero if any check fails.
// Build: cl /std:c++20 /EHsc /DVECS_ASSERT_HANDLER=vecsTestAssert /I include tests/tests.cpp src/vecs/core/*.cpp
#include <stdexcept>

/* Built with /DVECS_ASSERT_HANDLER=vecsTestAssert (for the library sources too): VECS assertions throw,
   in debug and release, so tests can check that misuse is detected. */
#ifndef VECS_ASSERT_HANDLER
#error "Build the tests with VECS_ASSERT_HANDLER=vecsTestAssert (see CMakeLists.txt)"
#endif
struct AssertionFailure : std::runtime_error
{
	using std::runtime_error::runtime_error;
};
void vecsTestAssert(const char* message, const char*, int) { throw AssertionFailure(message); }

#include <vecs/vecs.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <span>
#include <thread>
#include "vecs/utils/stable_sort.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

using namespace VECS;

/* Count every heap allocation in this binary so tests can prove a code path never allocates.
   Sanitizers bring their own operator new/delete, so under them nothing is replaced and the
   allocation checks are skipped (VECS_COUNTS_ALLOCATIONS is 0). */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	#define VECS_COUNTS_ALLOCATIONS 0
#elif defined(__has_feature)
	#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
		#define VECS_COUNTS_ALLOCATIONS 0
	#endif
#endif
#ifndef VECS_COUNTS_ALLOCATIONS
	#define VECS_COUNTS_ALLOCATIONS 1
#endif

static std::atomic<size_t> g_allocations{ 0 };

#if VECS_COUNTS_ALLOCATIONS
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
/* Every form is replaced, nothrow ones included, so each block is freed by the matching function. */
static void* countedAlloc(std::size_t size) noexcept
{
	++g_allocations;
	return std::malloc(size ? size : 1);
}
void* operator new(std::size_t size)
{
	if (void* p = countedAlloc(size))
		return p;
	throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return countedAlloc(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return countedAlloc(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

/* Aligned forms (component arrays are 64-byte aligned) must be counted too. */
static void* alignedAlloc(std::size_t size, std::align_val_t alignment) noexcept
{
	++g_allocations;
	const std::size_t a = static_cast<std::size_t>(alignment);
#ifdef _MSC_VER
	return _aligned_malloc(size ? size : 1, a);
#else
	return std::aligned_alloc(a, ((size ? size : 1) + a - 1) / a * a);
#endif
}
static void alignedFree(void* p) noexcept
{
#ifdef _MSC_VER
	_aligned_free(p);
#else
	std::free(p);
#endif
}
void* operator new(std::size_t size, std::align_val_t a)
{
	if (void* p = alignedAlloc(size, a))
		return p;
	throw std::bad_alloc();
}
void* operator new[](std::size_t size, std::align_val_t a) { return ::operator new(size, a); }
void* operator new(std::size_t size, std::align_val_t a, const std::nothrow_t&) noexcept { return alignedAlloc(size, a); }
void* operator new[](std::size_t size, std::align_val_t a, const std::nothrow_t&) noexcept { return alignedAlloc(size, a); }
void operator delete(void* p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete[](void* p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { alignedFree(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { alignedFree(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { alignedFree(p); }
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif
#endif

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(...)                                                                  \
	do {                                                                            \
		++g_checks;                                                                 \
		if (!(__VA_ARGS__)) { ++g_failures; std::printf("    FAILED %s:%d  %s\n", __FILE__, __LINE__, #__VA_ARGS__); } \
	} while (0)

/* Allocation checks, skipped where allocations are not counted (sanitizer builds). */
#if VECS_COUNTS_ALLOCATIONS
	#define CHECK_ALLOCATIONS(...) CHECK(__VA_ARGS__)
#else
	#define CHECK_ALLOCATIONS(...) ((void)sizeof(__VA_ARGS__)) /* names the variables, evaluates nothing */
#endif

#define CHECK_ASSERTS(...)                                                          	do {                                                                            		bool asserted_ = false;                                                     		try { __VA_ARGS__; } catch (const AssertionFailure&) { asserted_ = true; }  		CHECK(asserted_);                                                           	} while (0)

#define TEST(name) static void name(); static Registrar reg_##name(#name, name); static void name()

struct Registrar
{
	static std::vector<std::pair<const char*, void (*)()>>& all() { static std::vector<std::pair<const char*, void (*)()>> v; return v; }
	Registrar(const char* n, void (*f)()) { all().push_back({ n, f }); }
};

struct Position : Component
{
	float x = 0, y = 0, z = 0;
	Position() = default;
	Position(float a, float b, float c) : x(a), y(b), z(c) {}
};

struct Velocity : Component
{
	float x = 0, y = 0, z = 0;
	Velocity() = default;
	Velocity(float a, float b, float c) : x(a), y(b), z(c) {}
};

struct Tag : Component {};

struct MoveOnly : Component
{
	std::unique_ptr<int> value;
	MoveOnly() = default;
	explicit MoveOnly(int v) : value(std::make_unique<int>(v)) {}
};

struct NotAComponent { int x; };
struct MyEvent : Event { int value = 0; };

/* ---------------- Type safety ---------------- */

static_assert(isComponentType<Position>);
static_assert(isComponentType<MoveOnly>);
static_assert(!isComponentType<NotAComponent>);
static_assert(!isComponentType<int>);
static_assert(!isComponentType<const Position>);
static_assert(isEventType<MyEvent>);
static_assert(!isEventType<Position>);
static_assert(sizeof(Position) == 3 * sizeof(float), "Component tag base must add no size (no vptr)");
static_assert(std::is_trivially_copyable_v<Position>);
static_assert(!std::is_convertible_v<uint32_t, Entity>, "Entity must not be constructible from a raw integer");
static_assert(!std::is_convertible_v<ComponentHandle<Position>, bool>, "ComponentHandle bool conversion must be explicit");

/* ---------------- Storage ---------------- */

TEST(storage_attach_detach_keeps_mapping_consistent)
{
	EventManager events;
	ComponentStorage<Position> s;
	Entity e[5];
	for (uint32_t i = 0; i < 5; ++i)
	{
		e[i] = Entity{ i * 7 + 1, 1 }; // non-contiguous indices so index != slot
		CHECK(s.emplace(e[i], float(i), 0.f, 0.f) != nullptr);
	}
	CHECK(s.size() == 5);
	CHECK(s.emplace(e[2], 0.f, 0.f, 0.f) == nullptr); // duplicate rejected

	CHECK(s.remove(e[1]));   // middle
	CHECK(s.remove(e[4]));   // last
	CHECK(!s.remove(e[1]));  // already gone
	CHECK(s.size() == 3);

	for (int i : { 0, 2, 3 })
	{
		CHECK(s.contains(e[i]));
		CHECK(s.get(e[i]) && s.get(e[i])->x == float(i));
	}
	CHECK(!s.contains(e[1]) && !s.contains(e[4]));

	// Every dense slot maps back to itself.
	for (uint32_t slot = 0; slot < s.size(); ++slot)
		CHECK(s.slotOf(s.entities()[slot]) == slot);
}

struct PlainAggregate : Component { float x, y, z; };

TEST(emplace_aggregate_without_constructor)
{
	ComponentStorage<PlainAggregate> s;
	auto* a = s.emplace(Entity{ 0, 1 }, 1.0f, 2.0f, 3.0f);
	CHECK(a && a->x == 1 && a->y == 2 && a->z == 3);
	auto* b = s.emplace(Entity{ 1, 1 }, 4.0f); // remaining members value-initialised
	CHECK(b && b->x == 4 && b->z == 0);
	auto* c = s.emplace(Entity{ 2, 1 }); // value-initialised
	CHECK(c && c->x == 0);
}

TEST(storage_rejects_stale_generation)
{
	ComponentStorage<Position> s;
	s.emplace(Entity{ 3, 1 });
	CHECK(s.contains(Entity{ 3, 1 }));
	CHECK(!s.contains(Entity{ 3, 2 }));
	CHECK(s.get(Entity{ 3, 2 }) == nullptr);
}

TEST(storage_components_are_contiguous)
{
	ComponentStorage<Position> s;
	for (uint32_t i = 0; i < 1000; ++i)
		s.emplace(Entity{ i * 3, 1 }, float(i), 0.f, 0.f);
	auto comps = s.components();
	for (uint32_t i = 1; i < comps.size(); ++i)
		CHECK(&comps[i] == &comps[i - 1] + 1);
}

TEST(storage_large_sparse_indices_use_little_memory)
{
	ComponentStorage<Tag> s;
	s.emplace(Entity{ 5'000'000, 1 });
	CHECK(s.contains(Entity{ 5'000'000, 1 }));
	CHECK(s.memoryUsage() < 64 * 1024); // one 4 KB page + page table, not 5M slots
}

/* ---------------- Entities ---------------- */

TEST(entity_validity_after_destroy_and_reuse)
{
	EventManager events;
	Universe u(events);
	Entity a = u.createEntity(), b = u.createEntity(), c = u.createEntity();
	CHECK(u.destroyEntityNow(a));
	CHECK(!u.isValidEntity(a));
	CHECK(u.isValidEntity(b) && u.isValidEntity(c)); // destroying one entity leaves the others valid
	CHECK(!u.destroyEntityNow(a));                    // double destroy rejected
	CHECK(u.getNumEntities() == 2);

	Entity d = u.createEntity();
	CHECK(d.index == a.index);           // index recycled
	CHECK(d.generation != a.generation); // but with a new generation
	CHECK(!u.isValidEntity(a));
	CHECK(u.isValidEntity(d));
}

TEST(destroy_removes_all_components)
{
	EventManager events;
	Universe u(events);
	Entity a = u.createEntity();
	u.attachComponentNow(a, Position(1, 2, 3));
	u.attachComponentNow(a, Velocity(1, 1, 1));
	u.destroyEntityNow(a);

	Entity b = u.createEntity(); // reuses a's index
	CHECK(b.index == a.index);
	CHECK(!u.hasComponent<Position>(b));
	CHECK(!u.hasComponent<Velocity>(b));
	CHECK(u.getComponentManager()->getComponentStorage<Position>().size() == 0);
}

TEST(null_entity_is_never_valid)
{
	EventManager events;
	Universe u(events);
	CHECK(!u.isValidEntity(NULL_ENTITY));
	CHECK(!u.attachComponentNow(NULL_ENTITY, Position{}));
	CHECK(!u.attachComponent(NULL_ENTITY, Position{}));
}

/* ---------------- Deferred actions ---------------- */

TEST(deferred_operations_apply_on_tick)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	CHECK(u.attachComponent(e, Position(1, 2, 3)));
	CHECK(!u.hasComponent<Position>(e));
	u.tick();
	CHECK(u.hasComponent<Position>(e));
	CHECK(u.getComponent<Position>(e)->y == 2);

	CHECK(u.detachComponent<Position>(e));
	CHECK(u.hasComponent<Position>(e));
	u.tick();
	CHECK(!u.hasComponent<Position>(e));

	CHECK(u.destroyEntity(e));
	CHECK(u.isValidEntity(e));
	u.tick();
	CHECK(!u.isValidEntity(e));
}

TEST(deferred_attach_skipped_if_entity_destroyed_first)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	u.attachComponent(e, Position{});
	u.destroyEntityNow(e);
	Entity reused = u.createEntity();
	u.tick();
	CHECK(!u.hasComponent<Position>(reused)); // must not land on the recycled entity
}

TEST(move_only_components_supported)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	u.attachComponent(e, MoveOnly(42)); // deferred, needs a move-only queue
	u.tick();
	CHECK(u.getComponent<MoveOnly>(e) && *u.getComponent<MoveOnly>(e)->value == 42);
	Entity f = u.createEntity();
	u.emplaceComponent<MoveOnly>(f, 7);
	CHECK(*u.getComponent<MoveOnly>(f)->value == 7);
	u.destroyEntityNow(e); // swap-remove with a move-only type
	CHECK(*u.getComponent<MoveOnly>(f)->value == 7);
}

TEST(actions_queued_during_processing_run_next_tick)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	auto sub = events.subscribe<Events::ComponentAttached<Position>>([&](const auto& ev) {
		u.attachComponent(ev.entity, Velocity{});
	});
	u.attachComponent(e, Position{});
	u.tick();
	CHECK(u.hasComponent<Position>(e) && !u.hasComponent<Velocity>(e));
	u.tick();
	CHECK(u.hasComponent<Velocity>(e));
}

TEST(action_queue_reentrant_appends_reallocate_safely)
{
	ActionQueue q;
	int first = 0, second = 0;
	for (int i = 0; i < 4; ++i)
		q.add([&] {
			++first;
			for (int j = 0; j < 1000; ++j) // forces the buffer to reallocate while this action runs
				q.add([&] { ++second; });
		});
	q.processActions();
	CHECK(first == 4 && second == 0);
	CHECK(q.size() == 4000);
	q.processActions();
	CHECK(second == 4000 && q.size() == 0);
	q.shrinkToFit();
}

TEST(action_inline_and_heap_callables)
{
	int calls = 0;
	Action small([&calls] { ++calls; });
	char big[200] = {};
	Action large([&calls, big] { calls += 1 + big[0]; });
	Action moved = std::move(large);
	small.call();
	moved.call();
	CHECK(calls == 2);
	CHECK(!large);
}

/* ---------------- Iteration ---------------- */

TEST(eachComponent_writes_persist)
{
	EventManager events;
	Universe u(events);
	std::vector<Entity> ents;
	for (int i = 0; i < 100; ++i)
	{
		ents.push_back(u.createEntity());
		u.attachComponentNow(ents.back(), Position(float(i), 0, 0));
	}
	u.eachComponent<Position>([](Position& p) { p.x += 1; });
	u.eachComponent<Position>([](Entity, Position& p) { p.y += 1; });
	for (int i = 0; i < 100; ++i)
	{
		CHECK(u.getComponent<Position>(ents[i])->x == float(i + 1));
		CHECK(u.getComponent<Position>(ents[i])->y == 1);
	}
}

TEST(eachComponent_skips_entities_without_component)
{
	EventManager events;
	Universe u(events);
	for (int i = 0; i < 10; ++i)
	{
		Entity e = u.createEntity();
		if (i % 2 == 0) u.attachComponentNow(e, Position{});
	}
	int count = 0;
	u.eachComponent<Position>([&](Position&) { ++count; });
	CHECK(count == 5);
}

TEST(eachEntity_join_aligned_and_fragmented)
{
	EventManager events;
	Universe u(events);
	std::vector<Entity> ents;
	for (int i = 0; i < 200; ++i)
	{
		Entity e = u.createEntity();
		ents.push_back(e);
		u.attachComponentNow(e, Position(0, 0, 0));
		if (i % 3 != 0) u.attachComponentNow(e, Velocity(1, 2, 3));
	}
	// Fragment velocity order.
	for (int i = 199; i >= 0; i -= 7)
		if (u.detachComponentNow<Velocity>(ents[i])) u.attachComponentNow(ents[i], Velocity(1, 2, 3));

	int visits = 0;
	u.eachEntity<Position, Velocity>([&](Position& p, Velocity& v) { p.x += v.x; ++visits; });
	int expected = 0;
	for (int i = 0; i < 200; ++i) expected += (i % 3 != 0);
	CHECK(visits == expected);
	for (int i = 0; i < 200; ++i)
		CHECK(u.getComponent<Position>(ents[i])->x == ((i % 3 != 0) ? 1.f : 0.f));

	std::vector<Entity> seen;
	u.eachEntity<Velocity, Position>([&](Entity e, Velocity&, Position&) { seen.push_back(e); });
	CHECK(int(seen.size()) == expected);
	CHECK(u.entitiesWith<Position, Velocity>().size() == size_t(expected));
	CHECK(u.entitiesWith<Position>().size() == 200);
}

TEST(alignComponents_restores_lead_order)
{
	EventManager events;
	Universe u(events);
	std::vector<Entity> ents;
	for (int i = 0; i < 300; ++i)
	{
		ents.push_back(u.createEntity());
		u.attachComponentNow(ents.back(), Position(float(i), 0, 0));
	}
	// Velocity attached in a scrambled order, only to some entities.
	for (int i = 299; i >= 0; --i)
		if (i % 4 != 1) u.attachComponentNow(ents[(i * 37) % 300], Velocity(float((i * 37) % 300), 0, 0));

	u.alignComponents<Position, Velocity>();

	auto& pos = u.getComponentManager()->getComponentStorage<Position>();
	auto& vel = u.getComponentManager()->getComponentStorage<Velocity>();
	// Velocity's dense order is now Position's order restricted to shared entities.
	uint32_t v = 0;
	for (Entity e : pos.entities())
		if (vel.contains(e)) { CHECK(vel.entities()[v] == e); ++v; }
	CHECK(v == vel.size());
	// Data still belongs to the right entity and mappings are consistent.
	for (uint32_t slot = 0; slot < vel.size(); ++slot)
	{
		CHECK(vel.slotOf(vel.entities()[slot]) == slot);
		CHECK(vel.atSlot(slot).x == float(vel.entities()[slot].index));
	}
	int visits = 0;
	u.eachEntity<Position, Velocity>([&](Position& p, Velocity& vv) { CHECK(p.x == vv.x); ++visits; });
	CHECK(visits == int(vel.size()));
}

TEST(eachEntity_missing_storage_is_noop)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	u.attachComponentNow(e, Position{});
	int visits = 0;
	u.eachEntity<Position, Velocity>([&](Position&, Velocity&) { ++visits; });
	CHECK(visits == 0);
}

TEST(run_visits_live_entities_only)
{
	EventManager events;
	Universe u(events);
	Entity a = u.createEntity(), b = u.createEntity(), c = u.createEntity();
	u.destroyEntityNow(a);
	std::vector<Entity> seen;
	u.run([&](Entity e) { seen.push_back(e); });
	CHECK(seen.size() == 2);
	CHECK((seen[0] == b || seen[1] == b) && (seen[0] == c || seen[1] == c));
}

TEST(hasComponent_variadic)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	u.attachComponentNow(e, Position{});
	CHECK(u.hasComponent<Position>(e));
	CHECK(!u.hasComponent<Position, Velocity>(e));
	u.attachComponentNow(e, Velocity{});
	CHECK((u.hasComponent<Position, Velocity>(e)));
	CHECK((!u.hasComponent<Position, Velocity, Tag>(e)));
}

/* ---------------- Handles ---------------- */

TEST(handle_survives_growth_and_swap_remove)
{
	EventManager events;
	Universe u(events);
	Entity first = u.createEntity();
	auto h = u.attachComponentNow(first, Position(42, 0, 0));
	std::vector<Entity> others;
	for (int i = 0; i < 10000; ++i) // forces vector reallocation
	{
		others.push_back(u.createEntity());
		u.attachComponentNow(others.back(), Position{});
	}
	CHECK(h && h->x == 42);
	u.detachComponentNow<Position>(first); // last element swapped into its slot
	CHECK(!h);
	CHECK(h.get() == nullptr);
	auto h2 = u.getHandle<Position>(others.back());
	CHECK(h2 && h2.entity() == others.back());
}

/* ---------------- Events ---------------- */

TEST(detach_event_sees_the_detached_component)
{
	EventManager events;
	Universe u(events);
	Entity a = u.createEntity(), b = u.createEntity();
	u.attachComponentNow(a, Position(1, 0, 0));
	u.attachComponentNow(b, Position(2, 0, 0));
	float seen = -1;
	auto sub = events.subscribe<Events::ComponentDetached<Position>>([&](const auto& e) { seen = e.component->x; });
	u.detachComponentNow<Position>(a); // the event must see a's component, not the one swapped into its slot
	CHECK(seen == 1);
}

TEST(attach_event_only_on_success)
{
	EventManager events;
	Universe u(events);
	Entity a = u.createEntity();
	int attached = 0;
	auto sub = events.subscribe<Events::ComponentAttached<Position>>([&](const auto&) { ++attached; });
	u.attachComponentNow(a, Position{});
	u.attachComponentNow(a, Position{}); // duplicate
	CHECK(attached == 1);
}

TEST(destroy_emits_removed_and_detached_events)
{
	EventManager events;
	Universe u(events);
	Entity a = u.createEntity();
	u.attachComponentNow(a, Position(5, 0, 0));
	bool hadComponentOnRemove = false;
	int detached = 0;
	auto s1 = events.subscribe<Events::EntityRemoved>([&](const auto& e) { hadComponentOnRemove = u.hasComponent<Position>(e.entity); });
	auto s2 = events.subscribe<Events::ComponentDetached<Position>>([&](const auto&) { ++detached; });
	u.destroyEntityNow(a);
	CHECK(hadComponentOnRemove);
	CHECK(detached == 1);
}

TEST(listener_ids_are_stable)
{
	EventManager events;
	int a = 0, b = 0, c = 0;
	ListenerId ia = events.addEventListener<MyEvent>([&](const MyEvent&) { ++a; });
	ListenerId ib = events.addEventListener<MyEvent>([&](const MyEvent&) { ++b; });
	ListenerId ic = events.addEventListener<MyEvent>([&](const MyEvent&) { ++c; });
	CHECK(events.removeEventListener<MyEvent>(ia));
	CHECK(!events.removeEventListener<MyEvent>(ia)); // already removed
	CHECK(events.removeEventListener<MyEvent>(ic));  // removes exactly that listener
	events.emitEvent(MyEvent{});
	CHECK(a == 0 && b == 1 && c == 0);
	CHECK(events.removeEventListener<MyEvent>(ib));
	CHECK(!events.removeEventListener<MyEvent>(ListenerId(9999)));
}

TEST(subscription_raii)
{
	EventManager events;
	int calls = 0;
	{
		auto sub = events.subscribe<MyEvent>([&](const MyEvent&) { ++calls; });
		events.emitEvent(MyEvent{});
	}
	events.emitEvent(MyEvent{});
	CHECK(calls == 1);

	Subscription outlives;
	{
		EventManager temp;
		outlives = temp.subscribe<MyEvent>([](const MyEvent&) {});
	}
	CHECK(!outlives.isActive());
	CHECK(!outlives.unsubscribe()); // manager already gone, must not crash
}

struct ClassListener : EventListener<MyEvent>, EventListener<Events::EntityCreated>
{
	int myEvents = 0, created = 0;
	void handleEvent(const MyEvent& e) override { myEvents += e.value; }
	void handleEvent(const Events::EntityCreated&) override { ++created; }
};

TEST(class_listeners_with_multiple_inheritance)
{
	EventManager events;
	ClassListener l;
	events.addEventListener<MyEvent>(&l);
	events.addEventListener<Events::EntityCreated>(&l);
	MyEvent e; e.value = 3;
	events.emitEvent(e);
	events.emitEvent(Events::EntityCreated{});
	CHECK(l.myEvents == 3 && l.created == 1); // both listener bases receive their own events
	CHECK(events.removeEventListener<MyEvent>(&l));
	CHECK(!events.removeEventListener<MyEvent>(&l));
	events.emitEvent(e);
	CHECK(l.myEvents == 3);
}

TEST(listeners_modified_during_emit)
{
	EventManager events;
	int a = 0, b = 0, late = 0;
	ListenerId ib = 0;
	events.addEventListener<MyEvent>([&](const MyEvent&) {
		++a;
		events.removeEventListener<MyEvent>(ib);                              // remove a later listener
		events.addEventListener<MyEvent>([&](const MyEvent&) { ++late; });   // add during emit
	});
	ib = events.addEventListener<MyEvent>([&](const MyEvent&) { ++b; });
	events.emitEvent(MyEvent{});
	CHECK(a == 1 && b == 0 && late == 0);
	events.emitEvent(MyEvent{});
	CHECK(a == 2 && late == 1);
}

/* ---------------- ECS / systems ---------------- */

struct CountingSystem : System
{
	int ticks = 0, inits = 0, shutdowns = 0;
	void init() override { ++inits; }
	void shutdown() override { ++shutdowns; }
	void tick(float) override { ++ticks; CHECK(m_universe != nullptr); }
};

struct MinimalSystem : System
{
	void tick(float) override {}
};

TEST(ecs_universe_lifecycle)
{
	ECS ecs;
	CHECK(ecs.getUniverse() == nullptr);
	ecs.tick(); // no universe, no crash
	Universe* u = ecs.createUniverse();
	CHECK(u != nullptr);
	CHECK(ecs.createUniverse() == nullptr);

	CountingSystem sys;
	CHECK(ecs.getSystemManager()->registerSystem(&sys));
	CHECK(!ecs.getSystemManager()->registerSystem(&sys));
	ecs.tick();
	CHECK(sys.ticks == 1 && sys.inits == 1);

	ecs.destroyUniverse();
	ecs.tick(); // systems are not ticked without a universe
	CHECK(sys.ticks == 1);

	Universe* u2 = ecs.createUniverse(); // possible again after destroy
	CHECK(u2 != nullptr);
	ecs.tick();
	CHECK(sys.ticks == 2);

	Universe* u3 = ecs.resetUniverse();
	CHECK(u3 != nullptr && u3->getNumEntities() == 0);

	CHECK(ecs.getSystemManager()->removeSystem(&sys));
	CHECK(!ecs.getSystemManager()->removeSystem(&sys)); // removing an unregistered system is rejected
	CHECK(sys.shutdowns == 1);
	ecs.getSystemManager()->addSystem<MinimalSystem>();
}

TEST(universes_are_isolated)
{
	EventManager events;
	Universe a(events), b(events);
	Entity ea = a.createEntity();
	Entity eb = b.createEntity();
	a.attachComponentNow(ea, Position{});
	CHECK(a.hasComponent<Position>(ea));
	CHECK(!b.hasComponent<Position>(eb)); // each universe owns its own storages
}

TEST(owned_systems_shut_down_with_ecs)
{
	static int shutdowns = 0;
	struct S : System { void tick(float) override {} void shutdown() override { ++shutdowns; } };
	{
		ECS ecs;
		ecs.createUniverse();
		ecs.getSystemManager()->addSystem<S>();
	}
	CHECK(shutdowns == 1);
}

/* ---------------- Preallocation and GrowthPolicy::Fixed ---------------- */

struct Big : Component
{
	char data[128] = {};
};

/* A representative frame loop: spawn, deferred attach/detach/destroy, iterate, events. */
static void simulateFrames(ECS& ecs, Universe& u, int frames)
{
	std::array<Entity, 64> spawned{};
	for (int frame = 0; frame < frames; ++frame)
	{
		for (size_t i = 0; i < spawned.size(); ++i)
		{
			spawned[i] = u.createEntity();
			u.attachComponent(spawned[i], Position(float(i), 0, 0)); // deferred
			u.emplaceComponent<Velocity>(spawned[i], 1.0f, 0.0f, 0.0f); // immediate
		}
		ecs.tick();

		u.eachEntity<Position, Velocity>([](Position& p, const Velocity& v) { p.x += v.x; });
		u.eachComponent<Position>([](Entity, Position& p) { p.y += 1; });

		for (size_t i = 0; i < spawned.size(); i += 2)
			u.destroyEntity(spawned[i]);
		for (size_t i = 1; i < spawned.size(); i += 4)
			u.detachComponent<Velocity>(spawned[i]);
		ecs.tick();

		for (size_t i = 3; i < spawned.size(); i += 8)
			u.destroyEntityNow(spawned[i]);
		u.alignComponents<Position, Velocity>();
	}
}

TEST(reserved_growable_universe_frames_do_not_allocate)
{
	ECS ecs;
	Universe* u = ecs.createUniverse({ .reserve = { .entities = 2048, .actions = 256 } });
	u->reserveComponents<Position>(2048);
	u->reserveComponents<Velocity>(2048);
	int events = 0;
	auto sub = ecs.getEventManager()->subscribe<Events::ComponentAttached<Position>>([&](const auto&) { ++events; });

	const size_t before = g_allocations.load();
	simulateFrames(ecs, *u, 20);
	CHECK_ALLOCATIONS(g_allocations.load() - before == 0);
	CHECK(events == 20 * 64);
	CHECK(u->getOverflowCount() == 0);
}

TEST(stable_sort_keeps_equal_keys_in_order_without_allocating)
{
	struct Item
	{
		int key;
		int order;
	};
	std::vector<Item> items, scratch;
	items.reserve(1000);
	scratch.reserve(1000);
	uint32_t state = 12345;
	for (int i = 0; i < 1000; ++i)
	{
		state = state * 1664525u + 1013904223u;
		items.push_back({ static_cast<int>(state >> 24) % 17, i });
	}
	const size_t before = g_allocations.load();
	detail::stableSort(items, scratch, [](const Item& a, const Item& b) { return a.key < b.key; });
	CHECK_ALLOCATIONS(g_allocations.load() - before == 0);
	bool ordered = true;
	for (size_t i = 1; i < items.size(); ++i)
		if (items[i - 1].key > items[i].key || (items[i - 1].key == items[i].key && items[i - 1].order > items[i].order))
			ordered = false;
	CHECK(ordered);
	CHECK(items.size() == 1000);
}

TEST(fixed_universe_frames_do_not_allocate)
{
	ECS ecs;
	Universe* u = ecs.createUniverse({ .reserve = { .entities = 2048, .actions = 256 }, .growth = GrowthPolicy::Fixed });
	u->reserveComponents<Position>(2048);
	u->reserveComponents<Velocity>(2048);

	const size_t before = g_allocations.load();
	simulateFrames(ecs, *u, 20);
	CHECK_ALLOCATIONS(g_allocations.load() - before == 0);
	CHECK(u->getOverflowCount() == 0);
	CHECK(u->getNumEntities() > 0);
}

TEST(unreserved_universe_allocates_while_growing)
{
	// Sanity check that the allocation counter works: without reservations the same frames allocate.
	ECS ecs;
	Universe* u = ecs.createUniverse();
	const size_t before = g_allocations.load();
	simulateFrames(ecs, *u, 2);
	CHECK_ALLOCATIONS(g_allocations.load() - before > 0);
}

TEST(fixed_capacity_overflow_fails_cleanly)
{
	EventManager events;
	Universe u(events, { .reserve = { .entities = 4, .actions = 2 }, .growth = GrowthPolicy::Fixed, .assertOnOverflow = false });
	u.reserveComponents<Position>(2);

	// Entities
	Entity e[4];
	for (auto& ent : e)
		ent = u.createEntity();
	for (auto& ent : e)
		CHECK(u.isValidEntity(ent));
	CHECK(u.createEntity().isNull());
	CHECK(u.getOverflowCount() == 1);

	// Component storage capacity
	CHECK(u.emplaceComponent<Position>(e[0]));
	CHECK(u.emplaceComponent<Position>(e[1]));
	CHECK(!u.emplaceComponent<Position>(e[2]));
	CHECK(u.getOverflowCount() == 2);
	CHECK(!u.emplaceComponent<Position>(e[0])); // duplicate: rejected, but not an overflow
	CHECK(u.getOverflowCount() == 2);

	// Unreserved type
	CHECK(!u.attachComponentNow(e[0], Velocity{}));
	CHECK(u.getOverflowCount() == 3);

	// Action queue capacity
	int queued = 0;
	while (queued < 100 && u.detachComponent<Position>(e[queued % 2]))
		++queued;
	CHECK(queued >= 2 && queued < 100);
	CHECK(u.getOverflowCount() == 4);
	u.tick();
	CHECK(u.detachComponent<Position>(e[0])); // queue drained, room again
	u.tick();

	// Freed capacity is reusable
	CHECK(u.emplaceComponent<Position>(e[2]));
	CHECK(u.destroyEntityNow(e[3]));
	Entity reused = u.createEntity();
	CHECK(!reused.isNull());
	CHECK(reused.index == e[3].index);

	// shrinkToFit keeps the reservation in Fixed mode
	const size_t memory = u.memoryUsage();
	u.shrinkToFit();
	CHECK(u.memoryUsage() == memory);
}

TEST(fixed_capacity_defers_large_components_without_allocating)
{
	EventManager events;
	Universe u(events, { .reserve = { .entities = 4, .actions = 8 }, .growth = GrowthPolicy::Fixed, .assertOnOverflow = false });
	u.reserveComponents<Big>(4);
	Entity e = u.createEntity();
	static_assert(!Action::storesInline<Big>, "test needs a component larger than the inline action buffer");

	// Deferred attaches are stored by value in the type's own preallocated request buffer, so even a
	// component too large for a type-erased Action is queued without touching the heap.
	const size_t before = g_allocations;
	CHECK(u.attachComponent(e, Big{}));
	u.tick();
	CHECK_ALLOCATIONS(g_allocations == before);
	CHECK(u.hasComponent<Big>(e));
	CHECK(u.getOverflowCount() == 0);

	// Generic deferred actions still refuse captures that would need the heap.
	Big big{};
	CHECK(!u.defer([big](Universe&) { (void)big; }));
	CHECK(u.getOverflowCount() == 1);
}

TEST(reserve_extends_pages_of_existing_storages)
{
	EventManager events;
	Universe u(events, { .reserve = { .entities = 1000 } });
	u.reserveComponents<Position>(10);
	u.reserve({ .entities = 3000 });

	std::vector<Entity> ents;
	ents.reserve(3000);
	for (int i = 0; i < 3000; ++i)
		ents.push_back(u.createEntity());

	const size_t before = g_allocations.load();
	CHECK(u.emplaceComponent<Position>(ents[2500])); // index 2500 is in a page allocated by reserve()
	CHECK_ALLOCATIONS(g_allocations.load() - before == 0);
}

TEST(reset_universe_keeps_config_and_reservations)
{
	ECS ecs;
	Universe* u = ecs.createUniverse({ .reserve = { .entities = 16, .actions = 16 }, .growth = GrowthPolicy::Fixed, .assertOnOverflow = false });
	u->reserveComponents<Position>(8);
	u = ecs.resetUniverse();
	CHECK(u->getConfig().growth == GrowthPolicy::Fixed);
	CHECK(u->getConfig().reserve.entities == 16);
	Entity e = u->createEntity();
	CHECK(u->emplaceComponent<Position>(e));  // reservation replayed
	CHECK(!u->emplaceComponent<Velocity>(e)); // still not reserved
	CHECK(u->getOverflowCount() == 1);
}

TEST(grow_policy_grows_past_reservation)
{
	EventManager events;
	Universe u(events, { .reserve = { .entities = 4, .actions = 1 } });
	u.reserveComponents<Position>(2);
	for (int i = 0; i < 100; ++i)
	{
		Entity e = u.createEntity();
		CHECK(!e.isNull());
		CHECK(u.attachComponent(e, Position{}));
	}
	u.tick();
	CHECK(u.getComponentManager()->getComponentStorage<Position>().size() == 100);
	CHECK(u.getOverflowCount() == 0);
}

/* ---------------- Type IDs ---------------- */

namespace game { struct Health : Component { int hp = 100; }; }
struct Frozen : Component {};
struct Time { float elapsed = 0; uint32_t frame = 0; };
struct Settings { std::string name; };
struct Hit : Event { uint32_t entity = 0; };

TEST(type_ids_are_compile_time_names)
{
	static_assert(typeName<Position>() == "Position");
	static_assert(typeName<game::Health>() == "game::Health");
	static_assert(typeHash<Position> != typeHash<Velocity>);
	static_assert(typeHash<Position> == typeHash<const Position>);
	static_assert(typeHash<Position> == detail::fnv1a("Position")); // the same value in every module (DLL safe)
	static_assert(typeNameCheck<Position> != typeNameCheck<Velocity> && typeNameCheck<Position> != typeHash<Position>);
	CHECK(typeName<int>() == "int");
	// A storage keeps its type's name check, which typed lookups compare.
	EventManager events;
	Universe u(events);
	u.registerComponents<Position>();
	CHECK(u.getComponentManager()->findStorage(typeHash<Position>)->nameCheck() == typeNameCheck<Position>);
}

TEST(type_map_insert_find_grow)
{
	detail::TypeMap<int> map;
	for (uint64_t k = 1; k <= 500; ++k)
		map[k * 0x9E3779B97F4A7C15ull] = static_cast<int>(k);
	CHECK(map.size() == 500);
	bool all = true;
	for (uint64_t k = 1; k <= 500; ++k)
	{
		const int* v = map.find(k * 0x9E3779B97F4A7C15ull);
		all = all && v && *v == static_cast<int>(k);
	}
	CHECK(all);
	CHECK(map.find(12345) == nullptr);
	size_t visited = 0;
	map.forEach([&](uint64_t, int&) { ++visited; });
	CHECK(visited == 500);
}

/* ---------------- Queries ---------------- */

TEST(exclude_and_const_queries)
{
	EventManager events;
	Universe u(events);
	for (int i = 0; i < 30; ++i)
	{
		Entity e = u.createEntity();
		u.emplaceComponent<Position>(e, 0.0f, 0.0f, 0.0f);
		u.emplaceComponent<Velocity>(e, 1.0f, 0.0f, 0.0f);
		if (i % 3 == 0)
			u.emplaceComponent<Frozen>(e);
	}
	int moved = 0;
	u.eachEntity<Position, const Velocity>(exclude<Frozen>, [&](Position& p, const Velocity& v) { p.x += v.x; ++moved; });
	CHECK(moved == 20);
	CHECK(u.entitiesWith<Position>(exclude<Frozen>).size() == 20);
	CHECK(u.entitiesWith<const Position, const Velocity>().size() == 30);

	int single = 0;
	u.eachEntity<const Position>(exclude<Frozen, Tag>, [&](Entity, const Position& p) { single += p.x == 1.0f ? 1 : 0; });
	CHECK(single == 20);

	// const queries hand out const references
	u.eachComponent<const Position>([](auto& p) { static_assert(std::is_const_v<std::remove_reference_t<decltype(p)>>); });
	const Position* cp = u.getComponent<const Position>(u.getEntityManager()->aliveAt(0));
	CHECK(cp != nullptr);
}

/* ---------------- Groups and chunk iteration ---------------- */

TEST(groups_keep_shared_entities_packed)
{
	EventManager events;
	Universe u(events);
	std::vector<Entity> all;
	for (int i = 0; i < 2000; ++i)
	{
		Entity e = u.createEntity();
		all.push_back(e);
		if (i % 2 == 0) u.emplaceComponent<Position>(e, float(i), 0.0f, 0.0f);
		if (i % 3 == 0) u.emplaceComponent<Velocity>(e, float(i), 0.0f, 0.0f);
	}
	Group* g = u.group<Position, Velocity>();
	CHECK(g != nullptr);
	CHECK(u.group<Position, Velocity>() == g); // same group returned

	auto verify = [&] {
		auto& ps = u.getComponentManager()->getComponentStorage<Position>();
		auto& vs = u.getComponentManager()->getComponentStorage<Velocity>();
		uint32_t both = 0;
		for (Entity e : all)
			both += (u.isValidEntity(e) && ps.contains(e) && vs.contains(e)) ? 1 : 0;
		bool aligned = true;
		for (uint32_t i = 0; i < g->size(); ++i)
			aligned = aligned && ps.entities()[i] == vs.entities()[i] && ps.atSlot(i).x == vs.atSlot(i).x;
		uint32_t visited = 0;
		u.eachEntity<Position, Velocity>([&](Position& p, Velocity& v) { visited += p.x == v.x ? 1 : 0; });
		return both == g->size() && aligned && visited == both;
	};
	CHECK(verify());

	// churn: grouped attach/detach/destroy keep the invariant
	for (int i = 0; i < 2000; i += 7)
	{
		Entity e = all[i];
		if (u.hasComponent<Velocity>(e)) u.detachComponentNow<Velocity>(e);
		else if (u.hasComponent<Position>(e)) u.emplaceComponent<Velocity>(e, u.getComponent<Position>(e)->x, 0.0f, 0.0f);
		if (i % 5 == 0) u.destroyEntityNow(e);
	}
	CHECK(verify());

	// chunks over exactly the group: one aligned run of parallel arrays
	uint32_t chunkTotal = 0;
	CHECK(u.eachChunk<Position, const Velocity>([&](std::span<const Entity> e, std::span<Position> p, std::span<const Velocity> v) {
		chunkTotal += static_cast<uint32_t>(e.size());
		CHECK(p.size() == e.size() && v.size() == e.size());
	}));
	CHECK(chunkTotal == g->size());

	// a type can only belong to one group
	CHECK_ASSERTS(u.group<Position, Tag>());
}

TEST(group_subset_query_and_no_group_chunks)
{
	EventManager events;
	Universe u(events);
	u.group<Position, Velocity, Tag>();
	for (int i = 0; i < 100; ++i)
	{
		Entity e = u.createEntity();
		u.emplaceComponent<Position>(e);
		u.emplaceComponent<Velocity>(e);
		if (i % 2) u.emplaceComponent<Tag>(e);
	}
	int both = 0;
	u.eachEntity<Position, Velocity>([&](Position&, Velocity&) { ++both; }); // group prefix + probing the rest
	CHECK(both == 100);
	CHECK(!u.eachChunk<Position, Velocity>([](std::span<const Entity>, std::span<Position>, std::span<Velocity>) {}));
	CHECK(u.eachChunk<Position, Velocity, Tag>([](std::span<const Entity> e, std::span<Position>, std::span<Velocity>, std::span<Tag>) { CHECK(e.size() == 50); }));
}

TEST(component_arrays_are_cache_line_aligned)
{
	EventManager events;
	Universe u(events);
	for (int i = 0; i < 1000; ++i)
		u.emplaceComponent<Position>(u.createEntity());
	int chunks = 0;
	bool aligned = true;
	CHECK(u.eachChunk<Position>([&](std::span<const Entity>, std::span<Position> p) {
		++chunks;
		aligned = aligned && reinterpret_cast<uintptr_t>(p.data()) % 64 == 0;
	}, 16)); // 16 * 12 bytes = 192 = 3 cache lines
	CHECK(chunks == (1000 + 15) / 16);
	CHECK(aligned);
}

/* ---------------- Threading ---------------- */

TEST(thread_pool_parallel_for)
{
	ThreadPool pool(3);
	CHECK(pool.concurrency() == 4);
	std::vector<std::atomic<int>> hits(10000);
	pool.parallelFor(10000, 100, [&](uint32_t b, uint32_t e) {
		for (uint32_t i = b; i < e; ++i) hits[i].fetch_add(1);
	});
	bool once = true;
	for (auto& h : hits) once = once && h.load() == 1;
	CHECK(once);

	// nested parallelFor runs inline instead of deadlocking
	std::atomic<int> nested{ 0 };
	pool.parallelFor(8, 1, [&](uint32_t b, uint32_t e) {
		for (uint32_t i = b; i < e; ++i)
			pool.parallelFor(10, 1, [&](uint32_t nb, uint32_t ne) { nested.fetch_add(static_cast<int>(ne - nb)); });
	});
	CHECK(nested.load() == 80);

	// exceptions reach the caller and the pool stays usable
	bool caught = false;
	try { pool.parallelFor(100, 1, [](uint32_t b, uint32_t) { if (b == 57) throw std::runtime_error("x"); }); }
	catch (const std::runtime_error&) { caught = true; }
	CHECK(caught);
	std::atomic<int> after{ 0 };
	pool.parallelFor(100, 10, [&](uint32_t b, uint32_t e) { after.fetch_add(static_cast<int>(e - b)); });
	CHECK(after.load() == 100);
}

TEST(thread_pool_external_executor)
{
	struct CustomRunner
	{
		std::atomic<int> calls{ 0 };
		static void run(void* user, uint32_t chunkCount, ParallelExecutor::ChunkFn fn, void* chunkCtx)
		{
			auto* self = static_cast<CustomRunner*>(user);
			self->calls.fetch_add(1, std::memory_order_relaxed);
			// Run chunks across two worker threads in reverse order to exercise thread safety and ordering.
			std::atomic<uint32_t> next{ 0 };
			auto worker = [&] {
				for (uint32_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < chunkCount;)
					fn(chunkCtx, chunkCount - 1 - i);
			};
			std::thread t1(worker);
			std::thread t2(worker);
			t1.join();
			t2.join();
		}
	} runner;

	ParallelExecutor exec;
	exec.runChunks = &CustomRunner::run;
	exec.user = &runner;
	exec.concurrency = 2;

	ThreadPool pool(exec);
	CHECK(pool.concurrency() == 2);

	std::vector<std::atomic<int>> hits(2000);
	pool.parallelFor(2000, 100, [&](uint32_t b, uint32_t e) {
		CHECK(ThreadPool::insideParallelWork());
		for (uint32_t i = b; i < e; ++i) hits[i].fetch_add(1, std::memory_order_relaxed);
	});
	CHECK(runner.calls.load() == 1);
	bool once = true;
	for (auto& h : hits) once = once && h.load() == 1;
	CHECK(once);

	// Nested parallelFor inside an externally dispatched chunk runs inline and does not re-enter runChunks.
	std::atomic<int> nested{ 0 };
	pool.parallelFor(8, 1, [&](uint32_t b, uint32_t e) {
		for (uint32_t i = b; i < e; ++i)
			pool.parallelFor(10, 1, [&](uint32_t nb, uint32_t ne) { nested.fetch_add(static_cast<int>(ne - nb)); });
	});
	CHECK(nested.load() == 80);
	CHECK(runner.calls.load() == 2);

	// Exceptions thrown inside external chunks propagate to the caller and leave the pool usable.
	bool caught = false;
	try { pool.parallelFor(40, 2, [](uint32_t b, uint32_t) { if (b == 14) throw std::runtime_error("ext"); }); }
	catch (const std::runtime_error&) { caught = true; }
	CHECK(caught);
	std::atomic<int> after{ 0 };
	pool.parallelFor(40, 5, [&](uint32_t b, uint32_t e) { after.fetch_add(static_cast<int>(e - b)); });
	CHECK(after.load() == 40);

	// ECSConfig::executor produces bit-identical deferred request order and state hash vs serial execution.
	auto runScenario = [](const ECSConfig& config) {
		ECS ecs(config);
		Universe* u = ecs.createUniverse();
		u->registerComponents<Velocity>();
		std::vector<Entity> entities(1000);
		u->createEntities(entities);
		u->attachComponents<Position>(entities, Position(1.0f, 2.0f, 3.0f));
		std::vector<uint32_t> order;
		u->parallelEachComponent<Position>([&](Entity e, Position& p) {
			p.x += static_cast<float>(e.index);
			if (e.index % 7 == 0)
				u->defer([&order, id = e.index](Universe&) { order.push_back(id); });
			if (e.index % 5 == 0)
				u->attachComponent(e, Velocity(static_cast<float>(e.index), 0.0f, 0.0f));
		}, 64);
		ecs.flush();
		return std::pair{ u->hashState(), std::move(order) };
	};

	ECSConfig serialCfg;
	serialCfg.workerThreads = 0;
	ECSConfig extCfg;
	extCfg.workerThreads = 0;
	extCfg.executor = exec;
	const auto [serialHash, serialOrder] = runScenario(serialCfg);
	const auto [extHash, extOrder] = runScenario(extCfg);
	CHECK(extHash == serialHash);
	CHECK(extOrder == serialOrder);
}

TEST(parallel_iteration_matches_serial)
{
	ThreadPool pool(4);
	EventManager events;
	Universe u(events);
	u.setThreadPool(&pool);
	for (int i = 0; i < 50000; ++i)
	{
		Entity e = u.createEntity();
		u.emplaceComponent<Position>(e, 0.0f, 0.0f, 0.0f);
		if (i % 2) u.emplaceComponent<Velocity>(e, 1.0f, 2.0f, 3.0f);
		if (i % 10 == 0) u.emplaceComponent<Frozen>(e);
	}
	std::atomic<int> count{ 0 };
	u.parallelEachComponent<Position>([&](Position& p) { p.z += 1; count.fetch_add(1, std::memory_order_relaxed); }, 1024);
	CHECK(count.load() == 50000);

	std::atomic<int> moved{ 0 };
	u.parallelEachEntity<Position, const Velocity>(exclude<Frozen>, [&](Position& p, const Velocity& v) {
		p.x += v.x;
		moved.fetch_add(1, std::memory_order_relaxed);
	}, 512);
	int serial = 0;
	u.eachEntity<const Position, const Velocity>(exclude<Frozen>, [&](const Position& p, const Velocity&) { serial += p.x == 1.0f ? 1 : 0; });
	CHECK(moved.load() == 25000);
	CHECK(serial == 25000);

	u.group<Position, Velocity>();
	std::atomic<uint32_t> chunked{ 0 };
	CHECK(u.parallelEachChunk<Position, const Velocity>([&](std::span<const Entity> e, std::span<Position> p, std::span<const Velocity> v) {
		for (size_t i = 0; i < p.size(); ++i) p[i].y += v[i].y;
		chunked.fetch_add(static_cast<uint32_t>(e.size()));
	}, 1024));
	CHECK(chunked.load() == 25000);
	float ysum = 0;
	u.eachComponent<const Position>([&](const Position& p) { ysum += p.y; });
	CHECK(ysum == 50000.0f);
}

TEST(deferred_api_is_thread_safe)
{
	ThreadPool pool(4);
	EventManager events;
	Universe u(events);
	u.setThreadPool(&pool);
	u.registerComponents<Tag>();
	std::vector<Entity> made(20000);
	CHECK(u.createEntities(made) == 20000);
	CHECK(u.attachComponents<Position>(made, Position(1, 2, 3)) == 20000);

	std::atomic<int> received{ 0 };
	auto sub = events.subscribe<Hit>([&](const Hit&) { received.fetch_add(1); });
	std::atomic<int> deferred{ 0 };
	u.parallelEachComponent<Position>([&](Entity e, Position&) {
		if (e.index % 2 == 0) u.attachComponent(e, Tag{});
		if (e.index % 5 == 0) u.destroyEntity(e);
		if (e.index % 100 == 0) u.defer([&deferred](Universe&) { deferred.fetch_add(1); });
		if (e.index % 10 == 0) events.queueEvent(Hit{ {}, e.index });
		u.attachComponent(e, Velocity(0, 0, 0)); // first use of Velocity from worker threads goes through defer
	}, 256);
	CHECK(u.pendingCount() > 0);
	CHECK(received.load() == 0); // queued, not delivered yet
	u.tick();
	events.dispatchQueued();
	CHECK(received.load() == 2000);
	CHECK(deferred.load() == 200);
	CHECK(u.getNumEntities() == 16000);
	uint32_t tags = 0;
	u.eachComponent<Tag>([&](Tag&) { ++tags; });
	CHECK(tags == 8000); // even indices that were not destroyed: 10000 - 2000
	u.tick(); // Velocity requests forwarded through defer land one tick later
	CHECK(u.getComponentManager()->getComponentStorage<Velocity>().size() == 16000);

	// immediate structural changes inside a parallel section are rejected
	CHECK_ASSERTS(u.parallelEachComponent<Position>([&](Position&) { u.createEntity(); }));
}

/* ---------------- Deferred requests and bulk operations ---------------- */

TEST(typed_requests_apply_in_order)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	u.attachComponent(e, Position(1, 0, 0));
	u.detachComponent<Position>(e);
	u.attachComponent(e, Position(2, 0, 0));
	u.attachComponent(e, Position(3, 0, 0)); // already attached by then: ignored
	u.tick();
	CHECK(u.getComponent<Position>(e) && u.getComponent<Position>(e)->x == 2.0f);

	// a destroy in the same frame wins over attaches, whatever the order
	Entity d = u.createEntity();
	u.destroyEntity(d);
	u.attachComponent(d, Velocity());
	u.tick();
	CHECK(!u.isValidEntity(d));
	CHECK(u.getComponentManager()->getComponentStorage<Velocity>().size() == 0);
}

TEST(bulk_operations)
{
	EventManager events;
	Universe u(events, { .reserve = { .entities = 100 }, .growth = GrowthPolicy::Fixed, .assertOnOverflow = false });
	u.reserveComponents<Position>(60);
	std::array<Entity, 120> ents{};
	CHECK(u.createEntities(ents) == 100);
	CHECK(u.getOverflowCount() == 1);
	CHECK(ents[99].index == 99);
	std::span<const Entity> created(ents.data(), 100);
	CHECK(u.attachComponentsWith<Position>(created, [](Entity e) { return Position(float(e.index), 0, 0); }) == 60);
	CHECK(u.getOverflowCount() == 2);
	CHECK(u.getComponent<Position>(ents[59])->x == 59.0f);
	CHECK(u.attachComponents<Velocity>(created, Velocity()) == 0); // not reserved in Fixed mode
}

/* ---------------- Resources and snapshots ---------------- */

TEST(resources)
{
	EventManager events;
	Universe u(events);
	CHECK(u.getResource<Time>() == nullptr);
	u.setResource<Time>().frame = 7;
	u.setResource<Settings>(Settings{ "abc" });
	CHECK(u.hasResource<Time>());
	CHECK(u.getResource<const Time>()->frame == 7);
	CHECK(u.getResource<Settings>()->name == "abc");
	CHECK(u.removeResource<Settings>());
	CHECK(!u.hasResource<Settings>());
	CHECK(!u.removeResource<Settings>());
}

TEST(lookup_table_finds_components_without_calls)
{
	EventManager events;
	Universe u(events);
	std::vector<Entity> entities;
	for (int i = 0; i < 3000; ++i)
	{
		entities.push_back(u.createEntity());
		if (i % 3 == 0)
			u.emplaceComponent<Position>(entities.back(), float(i), 0.0f, 0.0f);
	}
	SparseSet* storage = u.getComponentManager()->findStorage(typeHash<Position>);
	const SparseSet::LookupTable table = storage->lookupTable();
	CHECK(table.count == 1000 && table.stride == sizeof(Position));
	const auto find = [&](Entity ent) -> const Position* {
		const uint32_t page = ent.index >> SparseSet::PAGE_BITS;
		if (page >= table.pageCount || !table.pages[page])
			return nullptr;
		const uint32_t slot = table.pages[page][ent.index & SparseSet::PAGE_MASK];
		if (slot == SparseSet::NPOS || table.entities[slot] != ent)
			return nullptr;
		return reinterpret_cast<const Position*>(static_cast<const std::byte*>(table.components) + size_t(slot) * table.stride);
	};
	bool matches = true;
	for (int i = 0; i < 3000; ++i)
		matches &= find(entities[i]) == u.getComponent<Position>(entities[i]);
	CHECK(matches);
	// A stale entity (its index reused) is not found.
	CHECK(u.destroyEntityNow(entities[3]));
	const Entity reused = u.createEntity();
	CHECK(reused.index == entities[3].index);
	CHECK(find(entities[3]) == nullptr);
}

TEST(raw_resources_by_key)
{
	EventManager events;
	Universe u(events);
	struct alignas(32) Wide { double values[4]; };
	const uint64_t key = runtimeTypeId("Script:Wide");
	const Wide initial{ { 1.0, 2.0, 3.0, 4.0 } };
	auto* wide = static_cast<Wide*>(u.setResourceRaw(key, sizeof(Wide), alignof(Wide), &initial, "Wide"));
	CHECK(wide && reinterpret_cast<uintptr_t>(wide) % alignof(Wide) == 0 && wide->values[3] == 4.0);
	CHECK(u.getResourceRaw(key) == wide);
	CHECK(u.getResources()->sizeOf(key) == sizeof(Wide));
	// Typed resources are found by key too.
	u.setResource<Time>().frame = 3;
	CHECK(static_cast<Time*>(u.getResourceRaw(typeHash<Time>))->frame == 3);
	// Zeros without an initial value; snapshots hold raw resources.
	const uint64_t zeroKey = runtimeTypeId("Script:Zero");
	CHECK(*static_cast<uint32_t*>(u.setResourceRaw(zeroKey, sizeof(uint32_t), alignof(uint32_t), nullptr, "Zero")) == 0);
	Snapshot snap;
	CHECK(u.saveSnapshot(snap));
	wide->values[0] = 9.0;
	CHECK(u.loadSnapshot(snap));
	CHECK(static_cast<Wide*>(u.getResourceRaw(key))->values[0] == 1.0);
	CHECK(u.removeResourceRaw(key) && u.getResourceRaw(key) == nullptr && !u.removeResourceRaw(key));
	CHECK(u.getResources()->sizeOf(key) == 0);
}

TEST(snapshot_roundtrip_and_rollback)
{
	EventManager events;
	Universe u(events);
	u.group<Position, Velocity>();
	u.setResource<Time>(Time{ 1.5f, 90 });
	std::vector<Entity> ents;
	for (int i = 0; i < 500; ++i)
	{
		Entity e = u.createEntity();
		ents.push_back(e);
		u.emplaceComponent<Position>(e, float(i), 0.0f, 0.0f);
		if (i % 2) u.emplaceComponent<Velocity>(e, 1.0f, 0.0f, 0.0f);
	}
	for (int i = 0; i < 500; i += 9) u.destroyEntityNow(ents[i]);

	Snapshot snap;
	CHECK(u.saveSnapshot(snap));
	const uint32_t aliveBefore = u.getNumEntities();
	const uint32_t groupBefore = u.getComponentManager()->findGroup<Position, Velocity>()->size();

	// diverge: move, destroy, create, change resource
	u.eachEntity<Position, const Velocity>([](Position& p, const Velocity& v) { p.x += v.x * 100; });
	for (int i = 1; i < 500; i += 4) u.destroyEntityNow(ents[i]);
	for (int i = 0; i < 50; ++i) u.emplaceComponent<Velocity>(u.createEntity());
	u.getResource<Time>()->frame = 1000;

	int detachedEvents = 0;
	auto sub = events.subscribe<Events::ComponentDetached<Position>>([&](const auto&) { ++detachedEvents; });
	CHECK(u.loadSnapshot(snap));
	CHECK(detachedEvents == 0); // loading emits no events
	CHECK(u.getNumEntities() == aliveBefore);
	CHECK(u.getComponentManager()->findGroup<Position, Velocity>()->size() == groupBefore);
	CHECK(u.getResource<Time>()->frame == 90);
	bool same = true;
	for (int i = 0; i < 500; ++i)
	{
		const bool alive = i % 9 != 0;
		same = same && u.isValidEntity(ents[i]) == alive;
		if (alive)
			same = same && u.getComponent<Position>(ents[i])->x == float(i) && u.hasComponent<Velocity>(ents[i]) == (i % 2 == 1);
	}
	CHECK(same);
	int joined = 0;
	u.eachEntity<Position, Velocity>([&](Position&, Velocity&) { ++joined; });
	CHECK(joined == static_cast<int>(groupBefore));
	Entity fresh = u.createEntity(); // entity allocator state restored too: recycles a freed index
	CHECK(!fresh.isNull());

	// a corrupted snapshot is rejected and changes nothing
	Snapshot bad;
	bad.assign(std::span<const std::byte>(snap.bytes().data(), snap.size() / 2));
	const uint32_t aliveNow = u.getNumEntities();
	CHECK(!u.loadSnapshot(bad));
	CHECK(u.getNumEntities() == aliveNow);

	// pending requests block saving; loading into a fresh universe needs the types registered
	u.attachComponent(fresh, Tag{});
	CHECK(!u.saveSnapshot(snap));
	u.tick();
	CHECK(u.saveSnapshot(snap));

	EventManager events2;
	Universe other(events2);
	CHECK(!other.loadSnapshot(snap)); // Position/Velocity/Tag storages and the Time resource do not exist
	other.registerComponents<Position, Velocity, Tag>();
	other.group<Position, Velocity>();
	other.setResource<Time>();
	CHECK(other.loadSnapshot(snap));
	CHECK(other.getNumEntities() == u.getNumEntities());
}

TEST(snapshot_respects_fixed_capacity)
{
	EventManager events;
	Universe big(events);
	for (int i = 0; i < 100; ++i) big.emplaceComponent<Position>(big.createEntity());
	Snapshot snap;
	CHECK(big.saveSnapshot(snap));

	Universe small(events, { .reserve = { .entities = 50 }, .growth = GrowthPolicy::Fixed, .assertOnOverflow = false });
	small.reserveComponents<Position>(50);
	small.emplaceComponent<Position>(small.createEntity());
	const size_t before = g_allocations;
	CHECK(!small.loadSnapshot(snap));
	CHECK(small.getNumEntities() == 1);
	CHECK_ALLOCATIONS(g_allocations == before);

	// non-trivially-copyable components cannot be snapshotted
	Universe withStrings(events);
	withStrings.emplaceComponent<MoveOnly>(withStrings.createEntity(), 5);
	CHECK(!withStrings.saveSnapshot(snap));
}

/* ---------------- Handle lifetime ---------------- */

TEST(handles_detect_destroyed_universe)
{
#if VECS_DEBUG_CHECKS
	ComponentHandle<Position> handle;
	{
		EventManager events;
		Universe u(events);
		Entity e = u.createEntity();
		handle = u.emplaceComponent<Position>(e);
		CHECK(handle);
	}
	CHECK_ASSERTS((void)handle.get());
#endif
}

/* ---------------- Systems ---------------- */

struct OrderSystem : System
{
	std::vector<int>* log;
	int id;
	OrderSystem(std::vector<int>* l, int i) : log(l), id(i) {}
	void tick(float) override { log->push_back(id); }
};

TEST(system_priorities_and_fixed_timestep)
{
	ECS ecs({ .workerThreads = 0, .fixedTimestep = 0.1f, .maxFixedStepsPerTick = 4 });
	ecs.createUniverse();
	std::vector<int> log;
	auto* sm = ecs.getSystemManager();
	sm->addSystemWith<OrderSystem>({ .priority = 5 }, &log, 3);
	sm->addSystemWith<OrderSystem>({ .priority = -1 }, &log, 1);
	sm->addSystemWith<OrderSystem>({ .priority = 5 }, &log, 4); // same priority: registration order
	sm->addSystemWith<OrderSystem>({ .priority = 0, .phase = UpdatePhase::Fixed }, &log, 0);

	ecs.tick(0.35f);
	CHECK((log == std::vector<int>{ 0, 0, 0, 1, 3, 4 }));
	CHECK(ecs.getFixedAlpha() > 0.49f && ecs.getFixedAlpha() < 0.51f);

	log.clear();
	ecs.tick(5.0f); // far behind: capped at 4 steps and the backlog dropped
	CHECK(std::count(log.begin(), log.end(), 0) == 4);
	CHECK(ecs.getFixedAlpha() == 0.0f);
}

struct AccessSystem : System
{
	std::function<void(SystemAccess&)> declare;
	std::function<void()> body;
	AccessSystem(std::function<void(SystemAccess&)> d, std::function<void()> b) : declare(std::move(d)), body(std::move(b)) {}
	void declareAccess(SystemAccess& a) override { declare(a); }
	void tick(float) override { body(); }
};

TEST(system_access_conflicts)
{
	SystemAccess a, b, c, d;
	a.writes<Position>().reads<Velocity>();
	b.reads<Velocity>();
	c.reads<Position>();
	CHECK(!a.conflictsWith(b));
	CHECK(a.conflictsWith(c));
	CHECK(c.conflictsWith(a));
	CHECK(d.isExclusive()); // undeclared
	CHECK(d.conflictsWith(b));
	SystemAccess none;
	none.none();
	CHECK(!none.conflictsWith(a));
}

TEST(parallel_systems_run_concurrently_and_respect_conflicts)
{
	ECS ecs({ .workerThreads = 3 });
	Universe* u = ecs.createUniverse();
	for (int i = 0; i < 1000; ++i)
	{
		Entity e = u->createEntity();
		u->emplaceComponent<Position>(e);
		u->emplaceComponent<Velocity>(e, 1.0f, 1.0f, 1.0f);
		u->emplaceComponent<game::Health>(e);
	}
	auto* sm = ecs.getSystemManager();
	std::atomic<int> concurrent{ 0 }, peak{ 0 };
	float seenX = 0;
	auto enter = [&] {
		const int now = concurrent.fetch_add(1) + 1;
		int p = peak.load();
		while (now > p && !peak.compare_exchange_weak(p, now)) {}
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		concurrent.fetch_sub(1);
	};

	sm->addSystem<AccessSystem>([](SystemAccess& a) { a.writes<Position>().reads<Velocity>(); },
		[&] { u->eachEntity<Position, const Velocity>([](Position& p, const Velocity& v) { p.x += v.x; }); enter(); });
	sm->addSystem<AccessSystem>([](SystemAccess& a) { a.writes<game::Health>(); },
		[&] { u->eachComponent<game::Health>([](game::Health& h) { h.hp += 1; }); enter(); });
	sm->addSystem<AccessSystem>([](SystemAccess& a) { a.reads<Velocity>(); },
		[&] { u->eachComponent<const Velocity>([](const Velocity&) {}); enter(); });
	sm->addSystem<AccessSystem>([](SystemAccess& a) { a.reads<Position>(); }, // conflicts with move: must run after it
		[&] { float x = 0; u->eachComponent<const Position>([&](const Position& p) { x += p.x; }); seenX = x; });

	CHECK(sm->batchCount(UpdatePhase::Variable) == 2);
	ecs.tick(0.016f);
	CHECK(peak.load() >= 2); // the first three systems overlapped
	CHECK(seenX == 1000.0f); // readPos saw move's writes: conflicting systems keep their order

	// debug builds check queries against the declaration
#if VECS_DEBUG_CHECKS
	auto& cheat = sm->addSystem<AccessSystem>([](SystemAccess& a) { a.reads<Position>(); },
		[&] { u->eachComponent<Position>([](Position&) {}); }); // writes without declaring
	CHECK_ASSERTS(ecs.tick(0.016f));
	sm->removeSystem(&cheat);
#endif
}

/* ---------------- Queued events and diagnostics ---------------- */

TEST(ecs_tick_delivers_queued_events)
{
	ECS ecs({ .workerThreads = 0 });
	ecs.createUniverse();
	int got = 0;
	auto sub = ecs.getEventManager()->subscribe<Hit>([&](const Hit& h) { got += static_cast<int>(h.entity); });
	ecs.getEventManager()->queueEvent(Hit{ {}, 5 });
	CHECK(got == 0);
	ecs.tick(0.0f);
	CHECK(got == 5);
}

TEST(debug_report_lists_components)
{
	EventManager events;
	Universe u(events);
	u.emplaceComponent<game::Health>(u.createEntity());
	u.setResource<Time>();
	const std::string report = u.debugReport();
	CHECK(report.find("game::Health") != std::string::npos);
	CHECK(report.find("1 alive") != std::string::npos);
	CHECK(report.find("resources  1") != std::string::npos);
}

/* ---------------- Run-time component types and raw access ---------------- */

/*The layout a scripting language would describe at run time; C++ only uses it to read the bytes back.*/
struct RtHealthLayout
{
	int32_t hp;
	float regen;
};

static RuntimeComponentDesc rtHealthDesc(const RtHealthLayout* defaults = nullptr)
{
	return { 0, "Managed:Test.Health", sizeof(RtHealthLayout), alignof(RtHealthLayout), defaults };
}

TEST(runtime_type_registration)
{
	EventManager events;
	Universe u(events);
	const RtHealthLayout defaults{ 100, 0.5f };
	const uint64_t id = u.registerRuntimeComponent(rtHealthDesc(&defaults));
	CHECK(id == runtimeTypeId("Managed:Test.Health"));
	CHECK(u.registerRuntimeComponent(rtHealthDesc()) == id); // identical again: same ID

	RuntimeComponentDesc resized = rtHealthDesc();
	resized.size = 16;
	CHECK(u.registerRuntimeComponent(resized) == 0); // same ID, different layout

	CHECK(u.registerRuntimeComponent({ 0, "", 4, 4 }) == 0);        // no name
	CHECK(u.registerRuntimeComponent({ 0, "Zero", 0, 1 }) == 0);    // no size
	CHECK(u.registerRuntimeComponent({ 0, "Align3", 6, 3 }) == 0);  // alignment not a power of two
	CHECK(u.registerRuntimeComponent({ 0, "Padding", 6, 4 }) == 0); // size not a multiple of alignment

	u.registerComponents<Position>();
	CHECK(u.registerRuntimeComponent({ typeHash<Position>, "Position", 12, 4 }) == 0); // C++ type owns the ID

	const ComponentTypeInfo info = u.getComponentTypeInfo(id);
	CHECK(info && info.runtime && info.size == sizeof(RtHealthLayout) && info.name == "Managed:Test.Health");
	const ComponentTypeInfo cpp = u.getComponentTypeInfo(typeHash<Position>);
	CHECK(cpp && !cpp.runtime && cpp.size == sizeof(Position) && cpp.alignment == alignof(Position));
	CHECK(!u.getComponentTypeInfo(12345));

	const auto types = u.getRuntimeComponents();
	CHECK(types.size() == 1 && types[0].id == id && types[0].defaultValue.size() == sizeof(RtHealthLayout));
	CHECK(u.debugReport().find("Managed:Test.Health") != std::string::npos);
}

TEST(runtime_attach_get_detach)
{
	EventManager events;
	Universe u(events);
	const RtHealthLayout defaults{ 100, 0.5f };
	const uint64_t id = u.registerRuntimeComponent(rtHealthDesc(&defaults));
	int attached = 0, detached = 0;
	auto s1 = events.subscribe<Events::RuntimeComponentAttached>([&](const auto& e) { attached += e.typeId == id; });
	auto s2 = events.subscribe<Events::RuntimeComponentDetached>([&](const auto& e) {
		detached += e.typeId == id;
		CHECK(u.hasComponentRaw(e.entity, id)); // still attached while listeners run
	});

	Entity a = u.createEntity(), b = u.createEntity(), c = u.createEntity();
	const RtHealthLayout value{ 7, 2.0f };
	auto* pa = static_cast<RtHealthLayout*>(u.attachComponentRawNow(a, id, &value));
	CHECK(pa && pa->hp == 7 && pa->regen == 2.0f);
	CHECK(u.attachComponentRawNow(a, id, &value) == nullptr); // already has one
	auto* pb = static_cast<RtHealthLayout*>(u.attachComponentRawNow(b, id)); // default value
	CHECK(pb && pb->hp == 100 && pb->regen == 0.5f);
	CHECK(attached == 2);
	CHECK(reinterpret_cast<uintptr_t>(u.getComponentManager()->findStorage(id)->rawData()) % VECS_COMPONENT_ALIGNMENT == 0);

	static_cast<RtHealthLayout*>(u.getComponentRaw(a, id))->hp = 8;
	CHECK(static_cast<const RtHealthLayout*>(u.readComponentRaw(a, id))->hp == 8);
	CHECK(u.hasComponentRaw(a, id) && !u.hasComponentRaw(c, id));
	CHECK(u.getComponentRaw(c, id) == nullptr);
	CHECK(u.attachComponentRawNow(a, 999, &value) == nullptr); // unknown type

	// Detach keeps the storage packed (swap with last).
	CHECK(u.detachComponentRawNow(a, id));
	CHECK(!u.detachComponentRawNow(a, id));
	CHECK(detached == 1);
	CHECK(static_cast<RtHealthLayout*>(u.getComponentRaw(b, id))->hp == 100);

	// Deferred requests are applied on tick, copying the data at request time.
	RtHealthLayout temp{ 1, 1.0f };
	CHECK(u.attachComponentRaw(c, id, &temp));
	temp.hp = 999;
	CHECK(u.detachComponentRaw(b, id));
	Entity d = u.createEntity();
	CHECK(u.attachComponentRaw(d, id));
	u.destroyEntity(d); // destroyed before the tick: its attach is applied first, then it is destroyed
	CHECK(u.pendingCount() == 4);
	u.tick();
	CHECK(u.pendingCount() == 0);
	CHECK(!u.hasComponentRaw(b, id));
	CHECK(static_cast<RtHealthLayout*>(u.getComponentRaw(c, id))->hp == 1);

	// Destroying an entity detaches its run-time components.
	u.destroyEntityNow(c);
	CHECK(u.getComponentManager()->findStorage(id)->size() == 0);
}

TEST(raw_access_for_cpp_types)
{
	EventManager events;
	Universe u(events);
	Entity e = u.createEntity();
	const Position p{ 1.0f, 2.0f, 3.0f };
	CHECK(u.attachComponentRawNow(e, typeHash<Position>, &p) == nullptr); // no storage yet
	u.registerComponents<Position, MoveOnly>();
	int typedEvents = 0;
	auto sub = events.subscribe<Events::ComponentAttached<Position>>([&](const auto&) { ++typedEvents; });
	auto* raw = static_cast<Position*>(u.attachComponentRawNow(e, typeHash<Position>, &p));
	CHECK(raw && raw == u.getComponent<Position>(e) && raw->y == 2.0f);
	CHECK(typedEvents == 1); // C++ types emit their typed events through the raw API too
	CHECK(u.detachComponentRawNow(e, typeHash<Position>) && !u.hasComponent<Position>(e));

	CHECK(u.attachComponentRaw(e, typeHash<Position>)); // deferred, default constructed
	u.tick();
	CHECK(u.hasComponent<Position>(e) && u.getComponent<Position>(e)->x == 0.0f);

	CHECK_ASSERTS(u.attachComponentRawNow(e, typeHash<MoveOnly>, raw)); // not copyable: cannot attach from data
	CHECK(u.attachComponentRawNow(e, typeHash<MoveOnly>) != nullptr);  // default construction is fine
}

TEST(each_chunk_raw_queries)
{
	EventManager events;
	Universe u(events);
	const uint64_t hp = u.registerRuntimeComponent(rtHealthDesc());
	const uint64_t pos = typeHash<Position>;
	const uint64_t tag = typeHash<Tag>;
	u.registerComponents<Position, Tag>();
	int expected = 0;
	for (int i = 0; i < 1000; ++i)
	{
		Entity e = u.createEntity();
		u.emplaceComponent<Position>(e, float(i), 0.0f, 0.0f);
		if (i % 2 == 0)
		{
			const RtHealthLayout h{ i, 0.0f };
			u.attachComponentRawNow(e, hp, &h);
		}
		if (i % 10 == 0)
			u.emplaceComponent<Tag>(e);
		expected += (i % 2 == 0 && i % 10 != 0) ? 1 : 0;
	}

	// A join with an exclusion: gathered chunks of at most 256, slots per column.
	const uint64_t both[] = { pos, hp };
	const uint64_t without[] = { tag };
	int seen = 0, chunks = 0;
	bool consistent = true;
	CHECK(u.eachChunkRaw({ both, without }, [&](const RawChunk& chunk) {
		++chunks;
		consistent &= !chunk.contiguous && chunk.count <= 256 && chunk.columnCount == 2;
		for (uint32_t i = 0; i < chunk.count; ++i)
		{
			const auto* p = static_cast<const Position*>(chunk.component(0, i));
			const auto* h = static_cast<const RtHealthLayout*>(chunk.component(1, i));
			consistent &= int(p->x) == h->hp && u.getComponent<Position>(chunk.entities[i]) == p;
			++seen;
		}
	}));
	CHECK(consistent && seen == expected && chunks == (expected + 255) / 256);

	// One type: contiguous columns, a single chunk by default.
	const uint64_t onlyHp[] = { hp };
	int total = 0;
	CHECK(u.eachChunkRaw({ onlyHp }, [&](const RawChunk& chunk) {
		CHECK(chunk.contiguous && chunk.slots == nullptr);
		total += chunk.count;
	}));
	CHECK(total == 500);

	// An owning group of exactly the queried types makes the join contiguous too; chunkSize splits it.
	Group* group = u.groupRaw(both);
	CHECK(group && group->size() == 500);
	CHECK(u.groupRaw(both) == group);
	CHECK(u.getComponentManager()->findGroup<Position>() == nullptr);
	chunks = 0;
	total = 0;
	CHECK(u.eachChunkRaw({ both }, [&](const RawChunk& chunk) {
		CHECK(chunk.contiguous);
		++chunks;
		total += chunk.count;
	}, 128));
	CHECK(chunks == 4 && total == 500);

	// eachEntityRaw writes through to the typed API.
	CHECK(u.eachEntityRaw({ both }, [](Entity, void* const* c) { static_cast<Position*>(c[0])->y = float(static_cast<RtHealthLayout*>(c[1])->hp); }));
	bool wrote = true;
	u.eachEntity<const Position>([&](const Position& p) { wrote &= (int(p.x) % 2 == 0) ? p.y == p.x : p.y == 0.0f; });
	CHECK(wrote);

	// Unknown types give zero chunks; an empty query is rejected.
	const uint64_t unknown[] = { pos, 4242 };
	CHECK(u.eachChunkRaw({ unknown }, [&](const RawChunk&) { CHECK(false); }));
	CHECK(!u.eachChunkRaw({}, [&](const RawChunk&) {}));

	// Structural changes inside a raw query assert like typed queries.
	Entity extra = u.createEntity();
	CHECK_ASSERTS(u.eachChunkRaw({ onlyHp }, [&](const RawChunk&) { u.attachComponentRawNow(extra, hp); }));
}

TEST(raw_join_in_step_is_handed_over_contiguous)
{
	EventManager events;
	Universe u(events);
	// In step: every entity gets both, in the same order, so the slots run consecutively.
	std::vector<Entity> entities;
	for (int i = 0; i < 600; ++i)
	{
		entities.push_back(u.createEntity());
		u.emplaceComponent<Position>(entities.back(), float(i), 0.0f, 0.0f);
		u.emplaceComponent<Velocity>(entities.back(), float(i), 0.0f, 0.0f);
	}
	const uint64_t ids[] = { typeHash<Position>, typeHash<Velocity> };
	const auto walk = [&](uint32_t& contiguousChunks, uint32_t& gatheredChunks) {
		contiguousChunks = gatheredChunks = 0;
		bool matched = true;
		uint32_t seen = 0;
		RawQueryIterator iterator(u, { .components = ids, .exclude = {}, .writeMask = 0 });
		RawChunk chunk;
		while (iterator.next(chunk))
		{
			(chunk.slots ? gatheredChunks : contiguousChunks) += 1;
			CHECK(chunk.contiguous == (chunk.slots == nullptr));
			for (uint32_t i = 0; i < chunk.count; ++i)
			{
				const auto* position = static_cast<const Position*>(chunk.component(0, i));
				const auto* velocity = static_cast<const Velocity*>(chunk.component(1, i));
				matched &= position == u.getComponent<Position>(chunk.entities[i]) && position->x == velocity->x;
			}
			seen += chunk.count;
		}
		CHECK(matched);
		return seen;
	};
	uint32_t contiguous = 0, gathered = 0;
	CHECK(walk(contiguous, gathered) == 600);
	CHECK(contiguous == 3);
	CHECK(gathered == 0);
	// Out of step: velocities removed from every third entity and added back, so they come last.
	for (int i = 0; i < 600; i += 3)
	{
		u.detachComponentNow<Velocity>(entities[i]);
		u.emplaceComponent<Velocity>(entities[i], float(i), 0.0f, 0.0f);
	}
	CHECK(walk(contiguous, gathered) == 600);
	CHECK(gathered > 0);
}

TEST(raw_query_iterator_pauses_and_resumes)
{
	EventManager events;
	Universe u(events);
	const uint64_t hp = u.registerRuntimeComponent(rtHealthDesc());
	const uint64_t pos = typeHash<Position>;
	u.registerComponents<Position>();
	for (int i = 0; i < 1000; ++i)
	{
		Entity e = u.createEntity();
		u.emplaceComponent<Position>(e, float(i), 0.0f, 0.0f);
		if (i % 3 == 0)
		{
			const RtHealthLayout h{ i, 0.0f };
			u.attachComponentRawNow(e, hp, &h);
		}
	}
	const int expected = (1000 + 2) / 3;

	// Two gathering iterators driven in turn: each keeps its own place and its own chunk buffers.
	const uint64_t both[] = { pos, hp };
	RawChunk a, b;
	{
		RawQueryIterator first(u, { both });
		RawQueryIterator second(u, { both }, 100);
		CHECK(first.isValid() && second.isValid());
		int seenFirst = 0, seenSecond = 0, chunksFirst = 0, chunksSecond = 0;
		bool consistent = true;
		bool moreFirst = true, moreSecond = true;
		while (moreFirst || moreSecond)
		{
			if (moreFirst && (moreFirst = first.next(a)))
			{
				++chunksFirst;
				for (uint32_t i = 0; i < a.count; ++i)
					consistent &= int(static_cast<const Position*>(a.component(0, i))->x) == static_cast<const RtHealthLayout*>(a.component(1, i))->hp;
				seenFirst += a.count;
			}
			if (moreSecond && (moreSecond = second.next(b)))
			{
				++chunksSecond;
				consistent &= b.count <= 100;
				for (uint32_t i = 0; i < b.count; ++i)
					consistent &= u.getComponent<Position>(b.entities[i]) == b.component(0, i);
				seenSecond += b.count;
			}
		}
		CHECK(consistent);
		CHECK(seenFirst == expected && chunksFirst == (expected + 255) / 256);
		CHECK(seenSecond == expected && chunksSecond == (expected + 99) / 100);
		CHECK(!first.next(a));
	}

	// While an iterator lives, its storages count as iterated; afterwards they do not.
	Entity extra = u.createEntity();
	{
		const uint64_t onlyHp[] = { hp };
		RawQueryIterator open(u, { onlyHp });
		CHECK(open.next(a) && a.contiguous && a.count == uint32_t(expected));
		CHECK_ASSERTS(u.attachComponentRawNow(extra, hp));
	}
	CHECK(u.attachComponentRawNow(extra, hp) != nullptr);

	// Invalid and empty queries.
	RawQueryIterator empty(u, {});
	CHECK(!empty.isValid() && !empty.next(a));
	const uint64_t unknown[] = { pos, 4242 };
	RawQueryIterator none(u, { unknown });
	CHECK(none.isValid() && !none.next(a));
}

TEST(zeroed_entity_is_null)
{
	EventManager events;
	Universe u(events);
	Entity zero;
	std::memset(&zero, 0, sizeof(zero));
	CHECK(zero.isNull() && zero == NULL_ENTITY && Entity{}.isNull());
	// The first entity takes index 0, and is still not the zeroed one.
	Entity first = u.createEntity();
	CHECK(first.index == 0 && !first.isNull() && first != zero);
	CHECK(u.isValidEntity(first) && !u.isValidEntity(zero));
	u.registerComponents<Position>();
	u.emplaceComponent<Position>(first, 1.0f, 2.0f, 3.0f);
	CHECK(u.getComponent<Position>(zero) == nullptr);
	CHECK(!u.hasComponent<Position>(zero));
	// A recycled index never comes back as generation 0.
	CHECK(u.destroyEntityNow(first));
	Entity again = u.createEntity();
	CHECK(again.index == 0 && again.generation == 2 && !again.isNull());
}

TEST(runtime_types_in_snapshots)
{
	EventManager events;
	Universe u(events);
	const uint64_t hp = u.registerRuntimeComponent(rtHealthDesc());
	const uint64_t pair[] = { typeHash<Position>, hp };
	u.registerComponents<Position>();
	u.groupRaw(pair);
	std::vector<Entity> ents;
	for (int i = 0; i < 100; ++i)
	{
		Entity e = u.createEntity();
		ents.push_back(e);
		const RtHealthLayout h{ i, 1.0f };
		u.attachComponentRawNow(e, hp, &h);
		if (i % 3 == 0)
			u.emplaceComponent<Position>(e, float(i), 0.0f, 0.0f);
	}
	Snapshot snap;
	CHECK(u.saveSnapshot(snap));
	const uint32_t groupSize = u.getComponentManager()->findStorage(hp)->group()->size();

	for (int i = 0; i < 100; i += 2)
		u.destroyEntityNow(ents[i]);
	static_cast<RtHealthLayout*>(u.getComponentRaw(ents[1], hp))->hp = -1;
	CHECK(u.loadSnapshot(snap));
	bool restored = true;
	for (int i = 0; i < 100; ++i)
	{
		const auto* h = static_cast<const RtHealthLayout*>(u.readComponentRaw(ents[i], hp));
		restored &= u.isValidEntity(ents[i]) && h && h->hp == i && u.hasComponent<Position>(ents[i]) == (i % 3 == 0);
	}
	CHECK(restored);
	CHECK(u.getComponentManager()->findStorage(hp)->group()->size() == groupSize);

	// A universe without the run-time type cannot load it.
	Universe missing(events);
	missing.registerComponents<Position>();
	CHECK(!missing.loadSnapshot(snap));

	// Neither can one where the type's size changed (e.g. a script recompiled with a new field).
	Universe changed(events);
	changed.registerComponents<Position>();
	RuntimeComponentDesc bigger = rtHealthDesc();
	bigger.size = 16;
	CHECK(changed.registerRuntimeComponent(bigger) == hp);
	changed.groupRaw(pair);
	CHECK(!changed.loadSnapshot(snap));

	// The same registration in a fresh universe loads it.
	Universe fresh(events);
	fresh.registerComponents<Position>();
	fresh.registerRuntimeComponent(rtHealthDesc());
	fresh.groupRaw(pair);
	CHECK(fresh.loadSnapshot(snap));
	CHECK(static_cast<const RtHealthLayout*>(fresh.readComponentRaw(ents[42], hp))->hp == 42);
}

TEST(runtime_types_fixed_capacity_and_reset)
{
	ECS ecs({ .workerThreads = 0 });
	Universe* u = ecs.createUniverse({ .reserve = { .entities = 64, .actions = 16 }, .growth = GrowthPolicy::Fixed, .assertOnOverflow = false });
	const uint64_t hp = u->registerRuntimeComponent(rtHealthDesc());
	Entity e = u->createEntity();
	CHECK(u->attachComponentRawNow(e, hp) == nullptr); // Fixed: not reserved yet
	CHECK(u->getOverflowCount() == 1);
	CHECK(u->reserveComponentsRaw(hp, 32));
	CHECK(!u->reserveComponentsRaw(777, 32));

	std::vector<Entity> ents(32);
	CHECK(u->createEntities(ents) == 32);
	const size_t before = g_allocations.load();
	for (Entity x : ents)
		u->attachComponentRawNow(x, hp);
	for (int i = 0; i < 16; ++i)
		u->detachComponentRaw(ents[i], hp);
	u->tick();
	for (int i = 0; i < 16; ++i)
		u->attachComponentRaw(ents[i], hp);
	u->tick();
	CHECK_ALLOCATIONS(g_allocations.load() - before == 0); // within the reservation nothing allocates
	CHECK(u->getComponentManager()->findStorage(hp)->size() == 32);
	CHECK(u->attachComponentRawNow(e, hp) == nullptr); // 33rd: over the limit
	CHECK(u->getOverflowCount() == 2);

	// resetUniverse keeps run-time types and their reservations.
	Universe* fresh = ecs.resetUniverse();
	CHECK(fresh->getComponentTypeInfo(hp).runtime);
	CHECK(fresh->getComponentManager()->findStorage(hp)->capacity() >= 32);
	CHECK(fresh->attachComponentRawNow(fresh->createEntity(), hp) != nullptr);
}

TEST(system_access_by_type_id)
{
	SystemAccess a, b;
	const uint64_t hp = runtimeTypeId("Managed:Test.Health");
	a.writes(hp).reads<Position>();
	b.reads(hp);
	CHECK(a.conflictsWith(b));
	CHECK(a.canWrite(hp) && b.canRead(hp) && !b.canWrite(hp));
	CHECK(a.readTypes().size() == 1 && a.writeTypes().size() == 1);
	CHECK(SystemAccess().reads(typeHash<Position>).canRead(typeHash<Position>));

	ECS ecs({ .workerThreads = 2 });
	Universe* u = ecs.createUniverse();
	u->registerRuntimeComponent(rtHealthDesc());
	Entity e = u->createEntity();
	u->attachComponentRawNow(e, hp);
	auto* sm = ecs.getSystemManager();
	const uint64_t q[] = { hp };
	int regen = 0;
	auto& reader = sm->addSystem<AccessSystem>([&](SystemAccess& acc) { acc.reads(hp); },
		[&] { u->eachChunkRaw({ q, {}, 0 }, [&](const RawChunk& c) { regen += static_cast<const RtHealthLayout*>(c.component(0, 0))->hp == 0; }); });
	ecs.tick(0.016f);
	CHECK(regen == 1);
#if VECS_DEBUG_CHECKS
	auto& cheat = sm->addSystem<AccessSystem>([&](SystemAccess& acc) { acc.reads(hp); },
		[&] { u->getComponentRaw(e, hp); }); // writes without declaring
	CHECK_ASSERTS(ecs.tick(0.016f));
	sm->removeSystem(&cheat);
	auto& cheatQuery = sm->addSystem<AccessSystem>([&](SystemAccess& acc) { acc.reads(hp); },
		[&] { u->eachChunkRaw({ q }, [](const RawChunk&) {}); }); // default writeMask writes everything
	CHECK_ASSERTS(ecs.tick(0.016f));
	sm->removeSystem(&cheatQuery);
#endif
	sm->removeSystem(&reader);
}

/* ---------------- Deterministic requests and state hashing ---------------- */

namespace DeterminismTest
{
	struct Health : Component { uint32_t value = 0; Health() = default; explicit Health(uint32_t v) : value(v) {} };
	struct Marked : Component {};

	/*Destroys every third entity and logs (through defer) the order entities are seen in.*/
	struct Reaper : System
	{
		std::vector<uint32_t>* log = nullptr;
		void declareAccess(SystemAccess& access) override { access.writes<Position>(); }
		void tick(float) override
		{
			Universe& u = *m_universe;
			u.parallelEachEntity<Position>([&](Entity e, Position& p) {
				p.x += 1.0f;
				if (e.index % 3 == 0)
					u.destroyEntity(e);
				if (e.index % 7 == 0)
					u.defer([this, index = e.index] { log->push_back(index); });
			}, 64);
		}
	};

	/*Attaches components whose existence depends on request order: attach, then detach in the same tick.*/
	struct Marker : System
	{
		void declareAccess(SystemAccess& access) override { access.writes<Health>().writes<Marked>().reads<Position>(); }
		void tick(float) override
		{
			Universe& u = *m_universe;
			u.parallelEachEntity<Health>([&](Entity e, Health& h) {
				h.value = h.value * 31u + e.index;
				if (e.index % 5 == 0)
				{
					u.attachComponent<Marked>(e, Marked{});
					u.detachComponent<Marked>(e);
				}
				else if (e.index % 5 == 1)
					u.attachComponent<Marked>(e, Marked{});
			}, 64);
		}
	};

	struct Result
	{
		uint64_t hash = 0;
		std::vector<uint32_t> log;
		std::vector<uint32_t> recreated;
	};

	Result run(uint32_t workers)
	{
		Result result;
		ECSConfig config;
		config.workerThreads = workers;
		ECS ecs(config);
		Universe& u = *ecs.createUniverse();
		u.setResource<Time>(Time{ 0.0f, 7 });
		for (uint32_t i = 0; i < 4000; ++i)
		{
			Entity e = u.createEntity();
			u.emplaceComponent<Position>(e, 0.0f, 0.0f, 0.0f);
			u.emplaceComponent<Health>(e, i);
		}
		Reaper reaper;
		reaper.log = &result.log;
		Marker marker;
		ecs.getSystemManager()->registerSystem(&reaper);
		ecs.getSystemManager()->registerSystem(&marker);
		for (int frame = 0; frame < 3; ++frame)
		{
			ecs.tick(1.0f / 60.0f);
			u.tick();
			/*New entities reuse freed indices, so their indices show the order destruction happened in.*/
			for (int i = 0; i < 10; ++i)
				result.recreated.push_back(u.createEntity().index);
		}
		u.tick();
		result.hash = u.hashState();
		ecs.getSystemManager()->clear();
		return result;
	}
}

TEST(deferred_requests_are_thread_count_independent)
{
	using namespace DeterminismTest;
	const Result single = run(0);
	CHECK(!single.log.empty());
	for (uint32_t workers : { 1u, 3u, 7u })
	{
		const Result threaded = run(workers);
		CHECK(threaded.hash == single.hash);
		CHECK(threaded.log == single.log);
		CHECK(threaded.recreated == single.recreated);
	}
	/*Chunks apply in index order, so the defer log is ascending within each frame.*/
	CHECK(std::is_sorted(single.log.begin(), single.log.begin() + static_cast<std::ptrdiff_t>(single.log.size() / 3)));
}

TEST(hash_state_tracks_contents)
{
	using namespace DeterminismTest;
	EventManager events;
	Universe u(events);
	u.registerComponents<Position, Health>();
	u.setResource<Time>(Time{ 2.0f, 3 });
	std::vector<Entity> ents;
	for (uint32_t i = 0; i < 300; ++i)
	{
		Entity e = u.createEntity();
		ents.push_back(e);
		u.emplaceComponent<Position>(e, float(i), 1.0f, 2.0f);
		if (i % 2) u.emplaceComponent<Health>(e, i);
	}
	for (uint32_t i = 0; i < 300; i += 11) u.destroyEntityNow(ents[i]);
	const uint64_t hash = u.hashState();
	CHECK(u.hashState() == hash);

	Snapshot snap;
	CHECK(u.saveSnapshot(snap));
	EventManager otherEvents;
	Universe other(otherEvents);
	other.registerComponents<Position, Health>();
	other.setResource<Time>(Time{});
	CHECK(other.loadSnapshot(snap));
	CHECK(other.hashState() == hash);

	/*Same contents built in another order hash the same.*/
	u.getComponent<Position>(ents[1])->x += 1.0f;
	CHECK(u.hashState() != hash);
	u.getComponent<Position>(ents[1])->x -= 1.0f;
	CHECK(u.hashState() == hash);
	u.detachComponentNow<Health>(ents[3]);
	u.attachComponentNow<Health>(ents[3], Health{ 3 });
	CHECK(u.hashState() == hash);

	u.getResource<Time>()->frame = 4;
	CHECK(u.hashState() != hash);
	u.getResource<Time>()->frame = 3;
	u.destroyEntityNow(ents[2]);
	CHECK(u.hashState() != hash);
	CHECK(u.loadSnapshot(snap));
	CHECK(u.hashState() == hash);
}

int main()
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	for (auto& [name, fn] : Registrar::all())
	{
		int before = g_failures;
		// An assertion outside CHECK_ASSERTS fails its test, not the whole run.
		try
		{
			fn();
		}
		catch (const AssertionFailure& failure)
		{
			std::printf("    assertion escaped the test: %s\n", failure.what());
			++g_failures;
		}
		std::printf("  [%s] %s\n", g_failures == before ? "PASS" : "FAIL", name);
	}
	std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
