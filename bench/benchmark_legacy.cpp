// Benchmark for the initial VECS API (commit 2ac4119); same workloads as bench/benchmark.cpp.
// It does not compile against the current headers. Build it against an export of that commit:
//   git archive 2ac4119 | tar -x -C <dir>
//   cl /O2 /std:c++20 /EHsc /DNDEBUG /I <dir>/include bench/benchmark_legacy.cpp <dir>/src/vecs/core/*.cpp psapi.lib
// The workloads mirror bench/benchmark.cpp exactly so results can be compared side by side.
#include <vecs/vecs.hpp>
#include "bench_common.hpp"

using namespace VECS;

struct Position : public Component
{
	float x = 0, y = 0, z = 0;
	Position() = default;
	Position(float a, float b, float c) : x(a), y(b), z(c) {}
};

struct Velocity : public Component
{
	float x = 0, y = 0, z = 0;
	Velocity() = default;
	Velocity(float a, float b, float c) : x(a), y(b), z(c) {}
};

template<int I>
struct Extra : public Component
{
	float v[4] = {};
};

// In 2ac4119 ECS leaves m_universe uninitialised; a static instance is zero-initialised first,
// which is the only way createUniverse() works reliably.
static ECS g_ecs;

template<int... I>
static void attachExtras(Universe* u, Entity e, std::integer_sequence<int, I...>)
{
	(u->getComponentManager()->attachComponent(e, Extra<I>{}), ...);
}

int main()
{
	constexpr uint32_t N = 10000; // MAX_ENTITIES in 2ac4119
	constexpr int REPS = 50;
	std::printf("VECS legacy benchmark, N = %u entities\n\n", N);

	std::mt19937 rng(1234);

	/* ---------------- Setup & memory ---------------- */
	std::printf("Memory\n");
	bench::Memory m0;
	Universe* u = nullptr;
	std::vector<Entity> ents;
	double createMs = bench::timeMs([&] {
		u = g_ecs.createUniverse();
		for (uint32_t i = 0; i < N; ++i)
			ents.push_back(u->createEntity());
	});
	bench::Memory m1;
	bench::printMemory("universe + entities", m0, m1);

	for (uint32_t i = 0; i < N; ++i)
	{
		u->attachComponent(ents[i], Position(float(i), 0, 0));
		u->attachComponent(ents[i], Velocity(1, 2, 3));
	}
	g_ecs.tick();
	bench::Memory m2;
	bench::printMemory("Position + Velocity on every entity", m1, m2);

	attachExtras(u, ents[0], std::make_integer_sequence<int, 8>{});
	bench::Memory m3;
	bench::printMemory("per extra component type (1 instance)", m2, m3, 8.0);
	bench::printMemory("total", m0, m3);

	/* ---------------- Timings ---------------- */
	std::printf("\nTimings (median of %d)\n", REPS);
	bench::printStat("create universe + entities (single run)", { createMs, createMs }, N);

	auto detachAll = [&] {
		for (auto e : ents) { u->detachComponent<Position>(e); u->detachComponent<Velocity>(e); }
		g_ecs.tick();
	};
	auto attachAll = [&] {
		for (uint32_t i = 0; i < N; ++i)
		{
			u->attachComponent(ents[i], Position(float(i), 0, 0));
			u->attachComponent(ents[i], Velocity(1, 2, 3));
		}
		g_ecs.tick();
	};

	// State: attached. Each run's setup puts the storage in the opposite state of the timed step.
	bench::printStat("attach 2 components (deferred + tick)", bench::run(REPS, detachAll, attachAll), N * 2);
	detachAll();
	bench::printStat("detach 2 components (deferred + tick)", bench::run(REPS, attachAll, detachAll), N * 2);
	attachAll();

	auto* cm = u->getComponentManager();
	auto sumX = [&] {
		double s = 0;
		for (auto e : ents) s += cm->getHandleFromEntity<Position>(e)->x;
		return s;
	};

	double before = sumX();
	bench::printStat("eachComponent<Position> (x += 1)", bench::run(REPS, [&] {
		u->eachComponent<Position>([](ComponentHandle<Position> p) { p->x += 1.0f; });
	}), N);
	double after = sumX();

	bench::printStat("eachEntity<Position, Velocity> (p += v)", bench::run(REPS, [&] {
		u->eachEntity<Position, Velocity>([](ComponentHandle<Position> p, ComponentHandle<Velocity> v) {
			p->x += v->x; p->y += v->y; p->z += v->z;
		});
	}), N);

	std::vector<Entity> shuffled = ents;
	std::shuffle(shuffled.begin(), shuffled.end(), rng);
	bench::printStat("random get<Position>", bench::run(REPS, [&] {
		double s = 0;
		for (auto e : shuffled) s += cm->getHandleFromEntity<Position>(e)->x;
		bench::sink(s);
	}), N);

	bench::printStat("hasComponent<Position, Velocity>", bench::run(REPS, [&] {
		uint32_t c = 0;
		for (auto e : shuffled) c += u->hasComponent<Position, Velocity>(e);
		bench::sink(c);
	}), N);

	// Fragment Velocity: detach and re-attach in random order so the two storages are no longer aligned.
	for (auto e : shuffled) u->detachComponent<Velocity>(e);
	g_ecs.tick();
	std::shuffle(shuffled.begin(), shuffled.end(), rng);
	for (auto e : shuffled) u->attachComponent(e, Velocity(1, 2, 3));
	g_ecs.tick();
	bench::printStat("eachEntity<Position, Velocity> fragmented", bench::run(REPS, [&] {
		u->eachEntity<Position, Velocity>([](ComponentHandle<Position> p, ComponentHandle<Velocity> v) {
			p->x += v->x; p->y += v->y; p->z += v->z;
		});
	}), N);

	/* ---------------- Correctness probes ---------------- */
	std::printf("\nCorrectness probes\n");
	bench::check("eachComponent writes persist", after - before == double(N) * REPS);
	std::printf("        sum(x) before %.0f, after %.0f, expected after %.0f\n", before, after, before + double(N) * REPS);

	u->destroyEntity(ents[0]);
	g_ecs.tick();
	bench::check("last entity still valid after destroying entity 0", u->isValidEntity(ents[N - 1]));
	Entity reused = u->createEntity();
	bench::check("recycled entity starts with no components", !u->hasComponent<Position>(reused));

	return 0;
}
