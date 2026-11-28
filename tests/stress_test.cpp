// Randomized stress test: drives a Universe with a random mix of immediate and deferred operations, groups,
// re-alignment, snapshots/rollback and parallel iteration, and checks it against a simple reference model
// after every step. Build with an address sanitizer to also catch memory errors:
//   cl /std:c++20 /EHsc /fsanitize=address /Zi /DVECS_ASSERT_HANDLER=vecsTestAssert /I include tests/stress_test.cpp src/vecs/core/*.cpp
// Usage: stress_test [seed] [steps]
#include <vecs/vecs.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <vector>

#ifndef VECS_ASSERT_HANDLER
#error "Build with VECS_ASSERT_HANDLER=vecsTestAssert"
#endif
void vecsTestAssert(const char* message, const char* file, int line)
{
	std::printf("VECS assertion: %s (%s:%d)\n", message, file, line);
	std::abort();
}

using namespace VECS;

struct A : Component { uint32_t v = 0; };
struct B : Component { uint32_t v = 0; };
struct C : Component { uint32_t v = 0; };

struct Model
{
	std::optional<uint32_t> a, b, c;
};

using Key = uint64_t;
static Key key(Entity e) { return (uint64_t(e.generation) << 32) | e.index; }
static Entity entityOf(Key k) { return Entity{ uint32_t(k), uint32_t(k >> 32) }; }

struct Pending
{
	Key entity;
	std::optional<uint32_t> value; /*empty = detach*/
};

static int g_failures = 0;
#define REQUIRE(cond, ...) do { if (!(cond)) { ++g_failures; std::printf("  step %zu: FAILED %s ", step, #cond); std::printf(__VA_ARGS__); std::printf("\n"); if (g_failures > 10) std::exit(1); } } while (0)

int main(int argc, char** argv)
{
	const uint32_t seed = argc > 1 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)) : 12345u;
	const size_t steps = argc > 2 ? static_cast<size_t>(std::strtoull(argv[2], nullptr, 10)) : 200000;
	std::mt19937 rng(seed);
	auto roll = [&](uint32_t n) { return static_cast<uint32_t>(rng() % n); };

	ThreadPool pool(3);
	EventManager events;
	Universe u(events);
	u.setThreadPool(&pool);
	u.registerComponents<A, B, C>();
	u.group<A, B>(); // A and B are grouped; C stays ungrouped

	std::map<Key, Model> model;
	std::vector<Pending> pendingA, pendingB, pendingC;
	std::vector<Key> pendingDestroy;
	uint32_t nextValue = 1;

	Snapshot snapshot;
	std::optional<std::map<Key, Model>> snapshotModel;

	auto randomEntity = [&]() -> Entity {
		if (model.empty()) return NULL_ENTITY;
		auto it = model.begin();
		std::advance(it, roll(static_cast<uint32_t>(std::min<size_t>(model.size(), 64)))); // bias to low keys, cheap
		if (roll(4) == 0) { it = model.begin(); std::advance(it, roll(static_cast<uint32_t>(model.size()))); }
		return entityOf(it->first);
	};

	auto applyPending = [&](std::vector<Pending>& list, std::optional<uint32_t> Model::*field) {
		for (auto& p : list)
		{
			auto it = model.find(p.entity);
			if (it == model.end()) continue;
			auto& slot = it->second.*field;
			if (p.value) { if (!slot) slot = p.value; }
			else slot.reset();
		}
		list.clear();
	};

	size_t step = 0;
	auto verify = [&]() {
		REQUIRE(u.getNumEntities() == model.size(), "%u vs %zu", u.getNumEntities(), model.size());
		size_t ab = 0, abNotC = 0, aCount = 0;
		for (auto& [k, m] : model)
		{
			const Entity e = entityOf(k);
			REQUIRE(u.isValidEntity(e), "entity %u", e.index);
			const A* a = u.getComponent<const A>(e);
			const B* b = u.getComponent<const B>(e);
			const C* c = u.getComponent<const C>(e);
			REQUIRE((a != nullptr) == m.a.has_value() && (!a || a->v == *m.a), "A of %u", e.index);
			REQUIRE((b != nullptr) == m.b.has_value() && (!b || b->v == *m.b), "B of %u", e.index);
			REQUIRE((c != nullptr) == m.c.has_value() && (!c || c->v == *m.c), "C of %u", e.index);
			ab += (m.a && m.b) ? 1 : 0;
			abNotC += (m.a && m.b && !m.c) ? 1 : 0;
			aCount += m.a ? 1 : 0;
		}
		size_t seen = 0, seenNotC = 0;
		u.eachEntity<const A, const B>([&](Entity e, const A& a, const B& b) {
			auto it = model.find(key(e));
			seen += (it != model.end() && it->second.a == a.v && it->second.b == b.v) ? 1 : 0;
		});
		u.eachEntity<const A, const B>(exclude<C>, [&](const A&, const B&) { ++seenNotC; });
		REQUIRE(seen == ab, "join %zu vs %zu", seen, ab);
		REQUIRE(seenNotC == abNotC, "exclude %zu vs %zu", seenNotC, abNotC);
		const Group* g = u.getComponentManager()->findGroup<A, B>();
		REQUIRE(g && g->size() == ab, "group size %u vs %zu", g ? g->size() : 0, ab);
		size_t chunked = 0;
		u.eachChunk<const A, const B>([&](std::span<const Entity> e, std::span<const A> a, std::span<const B> b) {
			for (size_t i = 0; i < e.size(); ++i)
			{
				auto it = model.find(key(e[i]));
				chunked += (it != model.end() && it->second.a == a[i].v && it->second.b == b[i].v) ? 1 : 0;
			}
		});
		REQUIRE(chunked == ab, "chunks %zu vs %zu", chunked, ab);
		std::atomic<size_t> parallelA{ 0 };
		u.parallelEachComponent<const A>([&](const A&) { parallelA.fetch_add(1, std::memory_order_relaxed); }, 64);
		REQUIRE(parallelA.load() == aCount, "parallel %zu vs %zu", parallelA.load(), aCount);
	};

	for (step = 0; step < steps; ++step)
	{
		const uint32_t op = roll(100);
		const Entity e = randomEntity();
		if (op < 14 || model.size() < 8)
		{
			const Entity made = u.createEntity();
			REQUIRE(!made.isNull() && !model.count(key(made)), "create");
			model[key(made)] = {};
		}
		else if (op < 18 && !e.isNull())
		{
			REQUIRE(u.destroyEntityNow(e), "destroyNow");
			model.erase(key(e));
		}
		else if (op < 22 && !e.isNull())
		{
			REQUIRE(u.destroyEntity(e), "destroy");
			pendingDestroy.push_back(key(e));
		}
		else if (op < 46 && !e.isNull())
		{
			const uint32_t which = roll(3), value = nextValue++;
			Model& m = model[key(e)];
			if (which == 0) { const bool had = m.a.has_value(); REQUIRE(bool(u.emplaceComponent<A>(e, A{ {}, value })) == !had, "attach A"); if (!had) m.a = value; }
			if (which == 1) { const bool had = m.b.has_value(); REQUIRE(bool(u.emplaceComponent<B>(e, B{ {}, value })) == !had, "attach B"); if (!had) m.b = value; }
			if (which == 2) { const bool had = m.c.has_value(); REQUIRE(bool(u.emplaceComponent<C>(e, C{ {}, value })) == !had, "attach C"); if (!had) m.c = value; }
		}
		else if (op < 58 && !e.isNull())
		{
			const uint32_t which = roll(3);
			Model& m = model[key(e)];
			if (which == 0) { REQUIRE(u.detachComponentNow<A>(e) == m.a.has_value(), "detach A"); m.a.reset(); }
			if (which == 1) { REQUIRE(u.detachComponentNow<B>(e) == m.b.has_value(), "detach B"); m.b.reset(); }
			if (which == 2) { REQUIRE(u.detachComponentNow<C>(e) == m.c.has_value(), "detach C"); m.c.reset(); }
		}
		else if (op < 80 && !e.isNull())
		{
			const uint32_t which = roll(3), value = nextValue++;
			const bool attach = roll(3) != 0;
			std::vector<Pending>& list = which == 0 ? pendingA : which == 1 ? pendingB : pendingC;
			bool ok = false;
			if (which == 0) ok = attach ? u.attachComponent(e, A{ {}, value }) : u.detachComponent<A>(e);
			if (which == 1) ok = attach ? u.attachComponent(e, B{ {}, value }) : u.detachComponent<B>(e);
			if (which == 2) ok = attach ? u.attachComponent(e, C{ {}, value }) : u.detachComponent<C>(e);
			REQUIRE(ok, "deferred request");
			list.push_back({ key(e), attach ? std::optional<uint32_t>(value) : std::nullopt });
		}
		else if (op < 84)
		{
			/*deferred requests from worker threads*/
			std::vector<Entity> targets;
			for (int i = 0; i < 8 && !model.empty(); ++i) targets.push_back(randomEntity());
			u.parallelEachComponent<const A>([&](Entity owner, const A&) {
				for (Entity t : targets)
					if (t == owner)
						u.attachComponent(owner, C{ {}, 0xC0FFEEu });
			}, 32);
			for (Entity t : targets)
			{
				const Model& m = model[key(t)];
				if (m.a) /*one request per matching target occurrence*/
					pendingC.push_back({ key(t), 0xC0FFEEu });
			}
		}
		else if (op < 92)
		{
			u.tick();
			applyPending(pendingA, &Model::a);
			applyPending(pendingB, &Model::b);
			applyPending(pendingC, &Model::c);
			for (Key k : pendingDestroy) model.erase(k);
			pendingDestroy.clear();
		}
		else if (op < 94)
		{
			u.alignComponents<C, A>(); // A is grouped: must be left alone
			u.alignComponents<A, C>();
		}
		else if (op < 97)
		{
			if (u.pendingCount() == 0)
			{
				REQUIRE(u.saveSnapshot(snapshot), "save");
				snapshotModel = model;
			}
		}
		else if (snapshotModel && u.pendingCount() == 0)
		{
			REQUIRE(u.loadSnapshot(snapshot), "load");
			model = *snapshotModel;
		}

		if (step % 64 == 0 || step + 1 == steps)
			verify();
	}

	u.tick();
	std::printf("stress seed %u: %zu steps, %zu entities at end, %d failures\n", seed, steps, model.size(), g_failures);
	return g_failures == 0 ? 0 : 1;
}
