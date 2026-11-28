// VECS core benchmark. bench/benchmark_legacy.cpp runs the same workloads against commit 2ac4119.
// Build: cl /O2 /std:c++20 /EHsc /DNDEBUG /I include /I bench bench/benchmark.cpp src/vecs/core/*.cpp psapi.lib
#include <vecs/vecs.hpp>
#include "bench_common.hpp"

#include <cstdlib>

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

template<int... I>
static void attachExtras(Universe* u, Entity e, std::integer_sequence<int, I...>)
{
	(u->attachComponentNow(e, Extra<I>{}), ...);
}

static void runSuite(uint32_t N, int REPS, bool probes)
{
	std::printf("VECS benchmark, N = %u entities\n\n", N);
	std::mt19937 rng(1234);
	ECS ecs;

	/* ---------------- Setup & memory ---------------- */
	std::printf("Memory\n");
	bench::Memory m0;
	Universe* u = nullptr;
	std::vector<Entity> ents;
	ents.reserve(N);
	double createMs = bench::timeMs([&] {
		u = ecs.createUniverse();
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
	ecs.tick();
	bench::Memory m2;
	bench::printMemory("Position + Velocity on every entity", m1, m2);
	u->shrinkToFit();
	bench::Memory m2s;
	bench::printMemory("  ...after Universe::shrinkToFit()", m1, m2s);
	size_t storageBytes = u->getComponentManager()->memoryUsage();

	attachExtras(u, ents[0], std::make_integer_sequence<int, 8>{});
	bench::Memory m3;
	bench::printMemory("per extra component type (1 instance)", m2s, m3, 8.0);
	bench::printMemory("total", m0, m3);
	std::printf("  %-44s %10.1f KB (exact, Position + Velocity storages)\n", "component storage heap", storageBytes / 1024.0);
	std::printf("  %-44s %10.1f KB (exact)\n", "per extra component type (1 instance)",
		(u->getComponentManager()->memoryUsage() - storageBytes) / 1024.0 / 8.0);

	/* ---------------- Timings ---------------- */
	std::printf("\nTimings (median of %d)\n", REPS);
	bench::printStat("create universe + entities (single run)", { createMs, createMs }, N);

	auto detachAll = [&] {
		for (auto e : ents) { u->detachComponent<Position>(e); u->detachComponent<Velocity>(e); }
		ecs.tick();
	};
	auto attachAll = [&] {
		for (uint32_t i = 0; i < N; ++i)
		{
			u->attachComponent(ents[i], Position(float(i), 0, 0));
			u->attachComponent(ents[i], Velocity(1, 2, 3));
		}
		ecs.tick();
	};

	// State: attached. Each run's setup puts the storage in the opposite state of the timed step.
	bench::printStat("attach 2 components (deferred + tick)", bench::run(REPS, detachAll, attachAll), N * 2);
	detachAll();
	bench::printStat("detach 2 components (deferred + tick)", bench::run(REPS, attachAll, detachAll), N * 2);
	attachAll();

	auto sumX = [&] {
		double s = 0;
		for (auto e : ents) s += u->getComponent<Position>(e)->x;
		return s;
	};

	double before = sumX();
	bench::printStat("eachComponent<Position> (x += 1)", bench::run(REPS, [&] {
		u->eachComponent<Position>([](Position& p) { p.x += 1.0f; });
	}), N);
	double after = sumX();

	bench::printStat("eachEntity<Position, Velocity> (p += v)", bench::run(REPS, [&] {
		u->eachEntity<Position, Velocity>([](Position& p, const Velocity& v) {
			p.x += v.x; p.y += v.y; p.z += v.z;
		});
	}), N);

	std::vector<Entity> shuffled = ents;
	std::shuffle(shuffled.begin(), shuffled.end(), rng);
	bench::printStat("random get<Position>", bench::run(REPS, [&] {
		double s = 0;
		for (auto e : shuffled) s += u->getComponent<Position>(e)->x;
		bench::sink(s);
	}), N);

	bench::printStat("hasComponent<Position, Velocity>", bench::run(REPS, [&] {
		uint32_t c = 0;
		for (auto e : shuffled) c += u->hasComponent<Position, Velocity>(e);
		bench::sink(c);
	}), N);

	// Fragment Velocity: detach and re-attach in random order so the two storages are no longer aligned.
	for (auto e : shuffled) u->detachComponent<Velocity>(e);
	ecs.tick();
	std::shuffle(shuffled.begin(), shuffled.end(), rng);
	for (auto e : shuffled) u->attachComponent(e, Velocity(1, 2, 3));
	ecs.tick();
	bench::printStat("eachEntity<Position, Velocity> fragmented", bench::run(REPS, [&] {
		u->eachEntity<Position, Velocity>([](Position& p, const Velocity& v) {
			p.x += v.x; p.y += v.y; p.z += v.z;
		});
	}), N);

	double alignMs = bench::timeMs([&] { u->alignComponents<Position, Velocity>(); });
	bench::printStat("alignComponents<Position, Velocity> (single run)", { alignMs, alignMs }, N);
	bench::printStat("eachEntity<Position, Velocity> realigned", bench::run(REPS, [&] {
		u->eachEntity<Position, Velocity>([](Position& p, const Velocity& v) {
			p.x += v.x; p.y += v.y; p.z += v.z;
		});
	}), N);

	if (!probes)
		return;

	/* ---------------- Correctness probes ---------------- */
	std::printf("\nCorrectness probes\n");
	bench::check("eachComponent writes persist", after - before == double(N) * REPS);
	std::printf("        sum(x) before %.0f, after %.0f, expected after %.0f\n", before, after, before + double(N) * REPS);

	u->destroyEntity(ents[0]);
	ecs.tick();
	bench::check("last entity still valid after destroying entity 0", u->isValidEntity(ents[N - 1]));
	Entity reused = u->createEntity();
	bench::check("recycled entity starts with no components", !u->hasComponent<Position>(reused));
}

int main(int argc, char** argv)
{
	uint32_t n = argc > 1 ? uint32_t(std::strtoul(argv[1], nullptr, 10)) : 10000;
	int reps = argc > 2 ? std::atoi(argv[2]) : 50;
	runSuite(n, reps, true);
	return 0;
}
